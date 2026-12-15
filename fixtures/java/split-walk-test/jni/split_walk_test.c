// The split walk test's library, which the app's set carries compressed in its ABI config split. It reports, in forms
// only, with the app's code path as <code>:
//   1. which files of the code path /proc/self/maps lists: the set's APKs (compared), and per file its lines, their
//      protections and whether their offsets are zero (shown only: the count depends on how ART and the resources
//      read each APK);
//   2. the names its own library goes by: dl_iterate_phdr's dlpi_name, dladdr's dli_fname, the l_name of its node in
//      the link_map list that the program's DT_DEBUG leads to, and the path of its code's line in /proc/self/maps;
//      and the form of its own lines in /proc/self/maps: each line's protection and file offset, whether the first
//      starts at the library's base and whether an ELF header is there. jni/ldflags.txt lays the library out on 16 KiB
//      pages in the file as in memory, so that the form is the same on a device with 4 KiB pages and one with 16 KiB;
//   3. the whole module list of dl_iterate_phdr as classes of names (system, apex, partition, app, apk, bracketed,
//      ...): where the app's libraries stand in it (compared), and its count, the count per class and the classes in
//      order (shown only: they differ by device).
// Lines that start with "device " are the shown ones; the Java side logs them with the tag split-walk-test-device.
// Every read of memory that the link_map list leads to goes through process_vm_readv, so that a wrong pointer fails a
// call instead of faulting.
#define _GNU_SOURCE  // process_vm_readv
#include <dlfcn.h>
#include <elf.h>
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
#include <sys/uio.h>
#include <unistd.h>

static char output[16384];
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

// `path` with the code path as <code>, else as it is; "null" for none.
static const char *masked(const char *path, char *out, size_t size) {
    if (path == NULL) {
        snprintf(out, size, "null");
    } else if (code_size > 0 && strncmp(path, code, code_size) == 0 &&
               (path[code_size] == '/' || path[code_size] == '\0')) {
        snprintf(out, size, "<code>%s", path + code_size);
    } else {
        snprintf(out, size, "%s", path);
    }
    return out;
}

// Reads `size` bytes of this process at `address` into `out`: 0, or the errno process_vm_readv set (EFAULT for a
// range that is not mapped; a short read counts as EFAULT).
static int peek(uintptr_t address, void *out, size_t size) {
    struct iovec local = {out, size};
    struct iovec remote = {(void *)address, size};
    const ssize_t read = process_vm_readv(getpid(), &local, 1, &remote, 1, 0);
    if (read < 0) return errno;
    return (size_t)read == size ? 0 : EFAULT;
}

// A string of this process at `address` into `out`, a byte at a time: 1, 0 when it does not end within `size` - 1
// bytes, -1 when a byte is not readable.
static int peek_string(uintptr_t address, char *out, size_t size) {
    for (size_t index = 0; index + 1 < size; ++index) {
        if (peek(address + index, &out[index], 1) != 0) return -1;
        if (out[index] == '\0') return 1;
    }
    out[size - 1] = '\0';
    return 0;
}

// --- 1. The code path's files in /proc/self/maps ---

#define FILE_COUNT 48

struct File {
    char key[256];  // the path below the code path
    int lines;
    char protections[64];  // the distinct ones, in the order of their first line
    int zero_offsets;
    int other_offsets;
    char form[256];  // each line's protection and offset, "r--p@0 r-xp@4000"
    uintptr_t first_start;
};

static struct File files[FILE_COUNT];
static int file_count;

static struct File *file_of(const char *key) {
    for (int index = 0; index < file_count; ++index) {
        if (strcmp(files[index].key, key) == 0) return &files[index];
    }
    if (file_count == FILE_COUNT) return NULL;
    struct File *file = &files[file_count++];
    memset(file, 0, sizeof *file);
    snprintf(file->key, sizeof file->key, "%s", key);
    return file;
}

static int by_key(const void *left, const void *right) {
    return strcmp(((const struct File *)left)->key, ((const struct File *)right)->key);
}

static bool ends_with(const char *text, const char *end) {
    const size_t length = strlen(text);
    const size_t end_length = strlen(end);
    return length >= end_length && strcmp(text + length - end_length, end) == 0;
}

// The maps line whose range holds `address`: its path into `path` (empty for an anonymous one); false for none.
static bool walk_maps(uintptr_t address, char *path, size_t size) {
    bool found = false;
    path[0] = '\0';
    file_count = 0;
    FILE *maps = fopen("/proc/self/maps", "re");
    if (maps == NULL) {
        say("maps: cannot open, errno %d\n", errno);
        return false;
    }
    char line[1024];
    while (fgets(line, sizeof line, maps) != NULL) {
        line[strcspn(line, "\n")] = '\0';
        unsigned long start = 0;
        unsigned long end = 0;
        unsigned long long offset = 0;
        char protection[8] = "";
        int name_at = 0;
        if (sscanf(line, "%lx-%lx %7s %llx %*s %*s %n", &start, &end, protection, &offset, &name_at) < 4) continue;
        const char *name = name_at > 0 ? line + name_at : "";
        if (address >= start && address < end) {
            snprintf(path, size, "%s", name);
            found = true;
        }
        if (code_size == 0 || strncmp(name, code, code_size) != 0 || name[code_size] != '/') continue;
        struct File *file = file_of(name + code_size + 1);
        if (file == NULL) continue;
        if (file->lines++ == 0) file->first_start = start;
        const size_t form_size = strlen(file->form);
        snprintf(file->form + form_size, sizeof file->form - form_size, "%s%s@%llx", form_size == 0 ? "" : " ",
                 protection, offset);
        if (offset == 0) {
            file->zero_offsets++;
        } else {
            file->other_offsets++;
        }
        if (strstr(file->protections, protection) == NULL &&
            strlen(file->protections) + strlen(protection) + 2 < sizeof file->protections) {
            if (file->protections[0] != '\0') strcat(file->protections, " ");
            strcat(file->protections, protection);
        }
    }
    fclose(maps);
    qsort(files, (size_t)file_count, sizeof files[0], by_key);
    say("maps set files:");
    int apks = 0;
    for (int index = 0; index < file_count; ++index) {
        if (strchr(files[index].key, '/') != NULL || !ends_with(files[index].key, ".apk")) continue;
        say("%s %s", apks++ == 0 ? "" : ",", files[index].key);
    }
    say("%s\n", apks == 0 ? " none" : "");
    for (int index = 0; index < file_count; ++index) {
        const struct File *file = &files[index];
        say("device maps <code>/%s: %d lines, %s, offset zero %d, other %d\n", file->key, file->lines,
            file->protections, file->zero_offsets, file->other_offsets);
    }
    return found;
}

// The form of the own library's lines, those of the file that `path` (its code's line, or null) names below the code
// path: walk_maps' list of them, whether the first starts at `base` (dladdr's dli_fbase) and holds an ELF header.
static void say_own_form(const char *path, uintptr_t base) {
    const struct File *own = NULL;
    if (path != NULL && code_size != 0 && strncmp(path, code, code_size) == 0 && path[code_size] == '/') {
        for (int index = 0; index < file_count; ++index) {
            if (strcmp(files[index].key, path + code_size + 1) == 0) own = &files[index];
        }
    }
    if (own == NULL) {
        say("own maps form: none\n");
        return;
    }
    unsigned char magic[SELFMAG];
    const int error = peek(own->first_start, magic, sizeof magic);
    say("own maps form: %d lines, %s; first at the base: %s; ELF header there: %s\n", own->lines, own->form,
        own->first_start == base ? "yes" : "no",
        error != 0 ? "unreadable" : memcmp(magic, ELFMAG, SELFMAG) == 0 ? "yes" : "no");
}

// --- 2. The own library's names ---

// The l_name of the link_map node at `base`, from the program's DT_DEBUG: 1 found, 0 not in the list, -1 no list.
static int link_map_name(uintptr_t base, char *out, size_t size) {
    const uintptr_t phdr = (uintptr_t)getauxval(AT_PHDR);
    const size_t phnum = (size_t)getauxval(AT_PHNUM);
    uintptr_t bias = 0;
    uintptr_t dynamic = 0;
    bool have_bias = false;
    for (size_t index = 0; index < phnum && index < 64; ++index) {
        ElfW(Phdr) header;
        if (peek(phdr + index * sizeof header, &header, sizeof header) != 0) return -1;
        if (header.p_type == PT_PHDR) bias = phdr - header.p_vaddr, have_bias = true;
        if (header.p_type == PT_DYNAMIC) dynamic = header.p_vaddr;
    }
    if (!have_bias || dynamic == 0) return -1;
    uintptr_t debug = 0;
    for (uintptr_t at = bias + dynamic;; at += sizeof(ElfW(Dyn))) {
        ElfW(Dyn) entry;
        if (peek(at, &entry, sizeof entry) != 0 || entry.d_tag == DT_NULL) break;
        if (entry.d_tag == DT_DEBUG) debug = (uintptr_t)entry.d_un.d_ptr;
    }
    struct r_debug state;
    if (debug == 0 || peek(debug, &state, sizeof state) != 0) return -1;
    uintptr_t node = (uintptr_t)state.r_map;
    for (int count = 0; node != 0 && count < 4096; ++count) {
        struct link_map map;
        if (peek(node, &map, sizeof map) != 0) return -1;
        if ((uintptr_t)map.l_addr == base) {
            if (map.l_name == NULL || peek_string((uintptr_t)map.l_name, out, size) < 0) {
                snprintf(out, size, "unreadable");
            }
            return 1;
        }
        node = (uintptr_t)map.l_next;
    }
    return 0;
}

// --- 3. The module list ---

#define MODULE_COUNT 2048

static const char *const classes[] = {"system", "apex", "partition", "app", "app-other", "apk", "data",
                                      "bracketed", "bare", "empty", "other"};
#define CLASS_COUNT (sizeof classes / sizeof classes[0])

// The class of a module's name, by where Android keeps such files.
static int class_of(const char *path) {
    if (path == NULL || path[0] == '\0') return 9;
    if (path[0] == '[') return 7;
    if (strchr(path, '/') == NULL) return 8;
    if (strstr(path, ".apk!/") != NULL) return 5;
    if (code_size > 0 && strncmp(path, code, code_size) == 0 && path[code_size] == '/') {
        return strncmp(path + code_size, "/lib/arm64/", 11) == 0 ? 3 : 4;
    }
    if (strncmp(path, "/data/", 6) == 0) return 6;
    if (strncmp(path, "/system/", 8) == 0) return 0;
    if (strncmp(path, "/apex/", 6) == 0) return 1;
    if (strncmp(path, "/vendor/", 8) == 0 || strncmp(path, "/system_ext/", 12) == 0 ||
        strncmp(path, "/product/", 9) == 0 || strncmp(path, "/odm/", 5) == 0) {
        return 2;
    }
    return 10;
}

struct Modules {
    int count;
    unsigned char class_at[MODULE_COUNT];
    uintptr_t own_base;
    int own_index;
    char own_name[512];
};

static int collect(struct dl_phdr_info *info, size_t size, void *data) {
    (void)size;
    struct Modules *modules = data;
    if (modules->count < MODULE_COUNT) {
        modules->class_at[modules->count] = (unsigned char)class_of(info->dlpi_name);
        if ((uintptr_t)info->dlpi_addr == modules->own_base) {
            modules->own_index = modules->count;
            snprintf(modules->own_name, sizeof modules->own_name, "%s", info->dlpi_name != NULL ? info->dlpi_name : "");
        }
    }
    modules->count++;
    return 0;
}

static struct Modules modules;

static void walk_modules(void) {
    const int count = modules.count < MODULE_COUNT ? modules.count : MODULE_COUNT;
    int last_system = -1;
    int first_app = -1;
    int apps = 0;
    int per_class[CLASS_COUNT] = {0};
    for (int index = 0; index < count; ++index) {
        const int class = modules.class_at[index];
        per_class[class]++;
        if (class <= 2) last_system = index;
        if (class == 3 || class == 5) {
            apps++;
            if (first_app < 0) first_app = index;
        }
    }
    say("modules: app libraries %d, own %s, after every system library %s, own last %s\n", apps,
        modules.own_index < 0 ? "not listed" : classes[modules.class_at[modules.own_index]],
        first_app < 0 ? "none" : first_app > last_system ? "yes" : "no",
        modules.own_index == count - 1 ? "yes" : "no");
    say("device modules: %d\n", modules.count);
    say("device module classes:");
    bool first = true;
    for (size_t class = 0; class < CLASS_COUNT; ++class) {
        if (per_class[class] == 0) continue;
        say("%s %s %d", first ? "" : ",", classes[class], per_class[class]);
        first = false;
    }
    say("\n");
    say("device module order:");
    for (int index = 0; index < count;) {
        int run = 1;
        while (index + run < count && modules.class_at[index + run] == modules.class_at[index]) run++;
        say("%s %s %d", index == 0 ? "" : ",", classes[modules.class_at[index]], run);
        index += run;
    }
    say("\n");
}

JNIEXPORT jstring JNICALL Java_io_github_kisame76_minato_test_splitwalk_SplitWalkApplication_walk(JNIEnv *env,
                                                                                                  jclass type,
                                                                                                  jstring path) {
    (void)type;
    output_size = 0;
    output[0] = '\0';
    const char *chars = (*env)->GetStringUTFChars(env, path, NULL);
    snprintf(code, sizeof code, "%s", chars != NULL ? chars : "");
    code_size = strlen(code);
    if (chars != NULL) (*env)->ReleaseStringUTFChars(env, path, chars);

    Dl_info own;
    char form[1024];
    const uintptr_t own_code = (uintptr_t)Java_io_github_kisame76_minato_test_splitwalk_SplitWalkApplication_walk;
    if (dladdr((void *)own_code, &own) == 0) {
        say("own dladdr: none\n");
        own.dli_fbase = NULL;
        own.dli_fname = NULL;
    }
    modules.count = 0;
    modules.own_base = (uintptr_t)own.dli_fbase;
    modules.own_index = -1;
    modules.own_name[0] = '\0';
    dl_iterate_phdr(collect, &modules);

    char line_path[1024];
    const bool own_line = walk_maps(own_code, line_path, sizeof line_path);
    say("own dlpi_name: %s\n", modules.own_index < 0 ? "not listed" : masked(modules.own_name, form, sizeof form));
    say("own dli_fname: %s\n", masked(own.dli_fname, form, sizeof form));
    char name[512];
    const int listed = link_map_name(modules.own_base, name, sizeof name);
    say("own l_name: %s\n", listed < 0 ? "no list" : listed == 0 ? "not in the list" : masked(name, form, sizeof form));
    say("own maps line: %s\n", !own_line ? "none" : masked(line_path, form, sizeof form));
    say_own_form(own_line ? line_path : NULL, modules.own_base);
    walk_modules();
    if (output_size > 0 && output[output_size - 1] == '\n') output[output_size - 1] = '\0';
    return (*env)->NewStringUTF(env, output);
}
