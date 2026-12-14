// The ELF self-parse test's library: finds libc, libm, libdl, liblog and itself the way crash reporters and in-memory
// symbol resolvers do, and reports per library, in forms and agreements only (never a path or an address):
//   1. its name from dl_iterate_phdr, the name dladdr gives for one of its symbols and whether dladdr's base holds an
//      ELF header, and the path /proc/self/maps shows for the mapping of that header;
//   2. its file opened by that name (for a library inside an APK, "<apk>!/<entry>", the APK at the mapping's offset)
//      and its ELF header read from the file, against the one in memory; what that file answers a write open, a
//      read-write open and access(W_OK), and its owner, group and mode bits from stat (owners as root, system or app);
//   3. the ELF header in memory read through process_vm_readv of the process itself, its program header count and
//      where its program headers lie, against what dl_iterate_phdr gives;
//   4. its dynamic section (PT_DYNAMIC): the GNU and the SysV hash tables, the symbol and the string table;
//   5. a known symbol looked up through each hash table, against dlsym.
// Every read of the process's memory goes through process_vm_readv, a field at a time, as such resolvers read it so
// that a wrong pointer fails a call instead of faulting.
#define _GNU_SOURCE  // process_vm_readv
#include <dlfcn.h>
#include <elf.h>
#include <errno.h>
#include <fcntl.h>
#include <jni.h>
#include <link.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <unistd.h>

__attribute__((visibility("default"), noinline)) int elf_self_parse_marker(int value) { return value + 1; }

static const struct {
    const char *name;
    const char *symbol;
} targets[] = {
    {"libc.so", "malloc"},
    {"libm.so", "sin"},
    {"libdl.so", "dlopen"},
    {"liblog.so", "__android_log_print"},
    {"libelf-self-parse-test.so", "elf_self_parse_marker"},
};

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

// Reads `size` bytes of this process at `address` into `out`: 0, or the errno process_vm_readv set (EFAULT for a
// range that is not mapped; a short read counts as EFAULT).
static int peek(uintptr_t address, void *out, size_t size) {
    struct iovec local = {out, size};
    struct iovec remote = {(void *)address, size};
    const ssize_t read = process_vm_readv(getpid(), &local, 1, &remote, 1, 0);
    if (read < 0) return errno;
    return (size_t)read == size ? 0 : EFAULT;
}

// The form of a library's name, as Android's forms go.
static const char *form_of(const char *path) {
    if (path == NULL || path[0] == '\0') return "empty";
    if (strchr(path, '/') == NULL) return "bare";
    if (strstr(path, ".apk!/") != NULL) return "apk";
    if (strncmp(path, "/data/app/", 10) == 0) return strstr(path, "/lib/arm64/") != NULL ? "app" : "other";
    static const char *const system[] = {"/system/", "/system_ext/", "/vendor/", "/product/", "/odm/"};
    for (size_t index = 0; index < sizeof system / sizeof system[0]; ++index) {
        if (strncmp(path, system[index], strlen(system[index])) == 0) return "system";
    }
    if (strncmp(path, "/apex/", 6) == 0) return "apex";
    return "other";
}

static const char *base_name(const char *path) {
    const char *slash = strrchr(path, '/');
    return slash != NULL ? slash + 1 : path;
}

struct Found {
    const char *wanted;
    bool found;
    char name[512];
    uintptr_t bias;
    const ElfW(Phdr) *phdr;
    ElfW(Half) phnum;
};

static int find(struct dl_phdr_info *info, size_t size, void *data) {
    (void)size;
    struct Found *found = data;
    if (info->dlpi_name == NULL || strcmp(base_name(info->dlpi_name), found->wanted) != 0) return 0;
    found->found = true;
    snprintf(found->name, sizeof found->name, "%s", info->dlpi_name);
    found->bias = (uintptr_t)info->dlpi_addr;
    found->phdr = info->dlpi_phdr;
    found->phnum = info->dlpi_phnum;
    return 1;
}

// The line of /proc/self/maps whose range holds `address`: its path and file offset; false for none.
static bool mapping_of(uintptr_t address, char *path, size_t path_size, uint64_t *offset) {
    FILE *maps = fopen("/proc/self/maps", "re");
    if (maps == NULL) return false;
    char line[1024];
    bool found = false;
    while (!found && fgets(line, sizeof line, maps) != NULL) {
        unsigned long long begin = 0, end = 0, at = 0;
        int name_at = 0;
        if (sscanf(line, "%llx-%llx %*s %llx %*s %*s %n", &begin, &end, &at, &name_at) < 3) continue;
        if (address < begin || address >= end) continue;
        found = true;
        *offset = at;
        const char *name = name_at > 0 ? line + name_at : "";
        snprintf(path, path_size, "%s", name);
        path[strcspn(path, "\n")] = '\0';
    }
    fclose(maps);
    return found;
}

static uint32_t gnu_hash(const char *name) {
    uint32_t hash = 5381;
    for (const unsigned char *at = (const unsigned char *)name; *at != '\0'; ++at) hash = hash * 33 + *at;
    return hash;
}

static uint32_t sysv_hash(const char *name) {
    uint32_t hash = 0;
    for (const unsigned char *at = (const unsigned char *)name; *at != '\0'; ++at) {
        hash = (hash << 4) + *at;
        const uint32_t high = hash & 0xf0000000;
        if (high != 0) hash ^= high >> 24;
        hash &= ~high;
    }
    return hash;
}

struct Tables {
    uintptr_t gnu_hash, hash, symtab, strtab;
};

// Whether the symbol at `index` of the symbol table is `name`: its name read from the string table.
static int symbol_is(const struct Tables *tables, uintptr_t bias, uint32_t index, const char *name, uintptr_t *value) {
    ElfW(Sym) symbol;
    if (peek(bias + tables->symtab + index * sizeof symbol, &symbol, sizeof symbol) != 0) return -1;
    char text[512];
    const size_t length = strlen(name) + 1;
    if (length > sizeof text || peek(bias + tables->strtab + symbol.st_name, text, length) != 0) return -1;
    if (memcmp(text, name, length) != 0 || symbol.st_shndx == SHN_UNDEF) return 0;
    *value = bias + symbol.st_value;
    return 1;
}

// "ok" (the table finds `name` at `expected`), "differs" (at another address), "missing", "absent" (no table) or
// "unreadable".
static const char *gnu_lookup(const struct Tables *tables, uintptr_t bias, const char *name, uintptr_t expected) {
    if (tables->gnu_hash == 0 || tables->symtab == 0 || tables->strtab == 0) return "absent";
    const uintptr_t table = bias + tables->gnu_hash;
    uint32_t header[4];  // nbucket, symoffset, bloom_size, bloom_shift
    if (peek(table, header, sizeof header) != 0 || header[0] == 0 || header[2] == 0) return "unreadable";
    const uint32_t hash = gnu_hash(name);
    const uintptr_t bloom = table + sizeof header;
    uint64_t word = 0;
    if (peek(bloom + ((hash / 64) % header[2]) * sizeof word, &word, sizeof word) != 0) return "unreadable";
    const uint64_t mask = (1ULL << (hash % 64)) | (1ULL << ((hash >> header[3]) % 64));
    if ((word & mask) != mask) return "missing";
    const uintptr_t buckets = bloom + header[2] * sizeof word;
    const uintptr_t chains = buckets + header[0] * sizeof(uint32_t);
    uint32_t index = 0;
    if (peek(buckets + (hash % header[0]) * sizeof index, &index, sizeof index) != 0) return "unreadable";
    if (index < header[1]) return "missing";
    for (int steps = 0; steps < 100000; ++steps, ++index) {
        uint32_t chained = 0;
        if (peek(chains + (index - header[1]) * sizeof chained, &chained, sizeof chained) != 0) return "unreadable";
        if ((chained | 1) == (hash | 1)) {
            uintptr_t value = 0;
            const int found = symbol_is(tables, bias, index, name, &value);
            if (found < 0) return "unreadable";
            if (found > 0) return value == expected ? "ok" : "differs";
        }
        if ((chained & 1) != 0) break;
    }
    return "missing";
}

static const char *sysv_lookup(const struct Tables *tables, uintptr_t bias, const char *name, uintptr_t expected) {
    if (tables->hash == 0 || tables->symtab == 0 || tables->strtab == 0) return "absent";
    const uintptr_t table = bias + tables->hash;
    uint32_t header[2];  // nbucket, nchain
    if (peek(table, header, sizeof header) != 0 || header[0] == 0) return "unreadable";
    uint32_t index = 0;
    if (peek(table + sizeof header + (sysv_hash(name) % header[0]) * sizeof index, &index, sizeof index) != 0) {
        return "unreadable";
    }
    const uintptr_t chains = table + sizeof header + header[0] * sizeof(uint32_t);
    for (int steps = 0; index != 0 && index < header[1] && steps < 100000; ++steps) {
        uintptr_t value = 0;
        const int found = symbol_is(tables, bias, index, name, &value);
        if (found < 0) return "unreadable";
        if (found > 0) return value == expected ? "ok" : "differs";
        if (peek(chains + index * sizeof index, &index, sizeof index) != 0) return "unreadable";
    }
    return "missing";
}

// "ok", or the errno a call answered, as "e<number>".
static void answer_of(char *out, size_t size, int error) {
    snprintf(out, size, error == 0 ? "ok" : "e%d", error);
}

// An owner or group by its role: root, system (AID_SYSTEM), the app's own, else its number.
static void role_of(char *out, size_t size, unsigned id, unsigned own) {
    if (id == 0) {
        snprintf(out, size, "root");
    } else if (id == 1000) {
        snprintf(out, size, "system");
    } else if (id == own) {
        snprintf(out, size, "app");
    } else {
        snprintf(out, size, "%u", id);
    }
}

static bool is_elf(const ElfW(Ehdr) *header) {
    return memcmp(header->e_ident, ELFMAG, SELFMAG) == 0 && header->e_ident[EI_CLASS] == ELFCLASS64 &&
           header->e_machine == EM_AARCH64;
}

static void walk_one(const char *wanted, const char *symbol_name) {
    struct Found found = {.wanted = wanted};
    dl_iterate_phdr(find, &found);
    if (!found.found) {
        say("%s: not listed by dl_iterate_phdr\n", wanted);
        return;
    }
    void *handle = dlopen(wanted, RTLD_NOW | RTLD_NOLOAD);
    void *symbol = handle != NULL ? dlsym(handle, symbol_name) : NULL;
    // 1. The names.
    Dl_info info;
    memset(&info, 0, sizeof info);
    const bool named = symbol != NULL && dladdr(symbol, &info) != 0 && info.dli_fname != NULL;
    ElfW(Ehdr) memory_header;
    const uintptr_t ehdr_at = named ? (uintptr_t)info.dli_fbase : 0;
    const int memory_error = named ? peek(ehdr_at, &memory_header, sizeof memory_header) : EINVAL;
    const bool memory_elf = memory_error == 0 && is_elf(&memory_header);
    char mapped[512] = "";
    uint64_t file_offset = 0;
    const bool in_maps = named && mapping_of(ehdr_at, mapped, sizeof mapped, &file_offset);
    const char *apk_end = strstr(found.name, ".apk!/");
    const size_t apk_length = apk_end != NULL ? (size_t)(apk_end - found.name) + 4 : 0;
    const char *maps_agrees = !in_maps                                    ? "none"
                              : strcmp(mapped, found.name) == 0           ? "same"
                              : apk_end != NULL && strlen(mapped) == apk_length &&
                                        strncmp(mapped, found.name, apk_length) == 0
                                  ? "apk-file"
                                  : "differs";
    say("%s: listed %s dladdr %s fbase %s maps %s\n", wanted, form_of(found.name),
        !named ? "none" : strcmp(info.dli_fname, found.name) == 0 ? "same" : "differs",
        !named ? "none" : memory_elf ? "elf" : "not-elf", maps_agrees);
    // 2. The file.
    char file[512];
    uint64_t at = 0;
    if (apk_end != NULL) {  // the APK, at the offset the library's first mapping has in it
        snprintf(file, sizeof file, "%.*s", (int)apk_length, found.name);
        at = in_maps ? file_offset : 0;
    } else {
        snprintf(file, sizeof file, "%s", found.name);
    }
    const int fd = open(file, O_RDONLY | O_CLOEXEC);
    const int open_error = fd < 0 ? errno : 0;
    ElfW(Ehdr) file_header;
    const bool file_read = fd >= 0 && pread(fd, &file_header, sizeof file_header, (off_t)at) == sizeof file_header;
    if (fd >= 0) close(fd);
    const char *equal = !file_read || memory_error != 0                                       ? "-"
                        : memcmp(&file_header, &memory_header, sizeof file_header) == 0 ? "yes"
                                                                                         : "no";
    char opened[16];
    snprintf(opened, sizeof opened, open_error == 0 ? "ok" : "e%d", open_error);
    say("%s: open %s%s ehdr %s memory-equal %s\n", wanted, apk_end != NULL ? "apk " : "", opened,
        !file_read ? "-" : is_elf(&file_header) ? "ok" : "bad", equal);
    // The same file's answers to a change: Android mounts its system and APEX partitions read-only, which answer a
    // write before the permission checks (EROFS); the app's own files keep their owners' modes. Nothing is written.
    char write_only[16], read_write[16], writable[16];
    const int write_fd = open(file, O_WRONLY | O_CLOEXEC);
    answer_of(write_only, sizeof write_only, write_fd < 0 ? errno : 0);
    if (write_fd >= 0) close(write_fd);
    const int both_fd = open(file, O_RDWR | O_CLOEXEC);
    answer_of(read_write, sizeof read_write, both_fd < 0 ? errno : 0);
    if (both_fd >= 0) close(both_fd);
    answer_of(writable, sizeof writable, access(file, W_OK) == 0 ? 0 : errno);
    struct stat status;
    char stated[16], owner[16] = "-", group[16] = "-", mode[8] = "-";
    const bool has_status = stat(file, &status) == 0;
    answer_of(stated, sizeof stated, has_status ? 0 : errno);
    if (has_status) {
        role_of(owner, sizeof owner, (unsigned)status.st_uid, (unsigned)getuid());
        role_of(group, sizeof group, (unsigned)status.st_gid, (unsigned)getgid());
        snprintf(mode, sizeof mode, "%04o", (unsigned)(status.st_mode & 07777));
    }
    say("%s: write-open %s rdwr-open %s access-w %s stat %s %s:%s %s\n", wanted, write_only, read_write, writable,
        stated, owner, group, mode);
    // 3. The header in memory.
    if (memory_error != 0) {
        if (named) {
            say("%s: memory ehdr e%d\n", wanted, memory_error);
        } else {
            say("%s: memory ehdr no dladdr base\n", wanted);
        }
    } else {
        say("%s: memory ehdr %s phnum %s phdr %s\n", wanted, memory_elf ? "ok" : "bad",
            memory_header.e_phnum == found.phnum ? "same" : "differs",
            ehdr_at + memory_header.e_phoff == (uintptr_t)found.phdr ? "at-phoff" : "elsewhere");
    }
    // 4. The dynamic section, from dl_iterate_phdr's program headers.
    struct Tables tables = {0, 0, 0, 0};
    bool dynamic = false;
    for (ElfW(Half) index = 0; index < found.phnum; ++index) {
        ElfW(Phdr) header;
        if (peek((uintptr_t)(found.phdr + index), &header, sizeof header) != 0) continue;
        if (header.p_type != PT_DYNAMIC) continue;
        dynamic = true;
        for (uintptr_t entry = found.bias + header.p_vaddr;; entry += sizeof(ElfW(Dyn))) {
            ElfW(Dyn) dyn;
            if (peek(entry, &dyn, sizeof dyn) != 0 || dyn.d_tag == DT_NULL) break;
            // bionic leaves d_ptr unrelocated: a vaddr of the library, as in the file.
            if (dyn.d_tag == DT_GNU_HASH) tables.gnu_hash = dyn.d_un.d_ptr;
            if (dyn.d_tag == DT_HASH) tables.hash = dyn.d_un.d_ptr;
            if (dyn.d_tag == DT_SYMTAB) tables.symtab = dyn.d_un.d_ptr;
            if (dyn.d_tag == DT_STRTAB) tables.strtab = dyn.d_un.d_ptr;
        }
    }
    say("%s: dynamic %s gnu-hash %s hash %s symtab %s strtab %s\n", wanted, dynamic ? "ok" : "none",
        tables.gnu_hash != 0 ? "yes" : "no", tables.hash != 0 ? "yes" : "no", tables.symtab != 0 ? "yes" : "no",
        tables.strtab != 0 ? "yes" : "no");
    // 5. The symbol through each table, against dlsym.
    const uintptr_t expected = (uintptr_t)symbol;
    const char *by_gnu = gnu_lookup(&tables, found.bias, symbol_name, expected);
    const char *by_sysv = sysv_lookup(&tables, found.bias, symbol_name, expected);
    say("%s: %s dlsym %s gnu %s hash %s\n", wanted, symbol_name, symbol != NULL ? "ok" : "missing", by_gnu, by_sysv);
}

JNIEXPORT jstring JNICALL Java_io_github_kisame76_minato_test_elfselfparse_ElfSelfParseApplication_walk(JNIEnv *env,
                                                                                                       jclass type) {
    (void)type;
    output_size = 0;
    output[0] = '\0';
    // Keep the marker from being dropped: the library calls it, so its symbol stays exported and defined.
    if (elf_self_parse_marker(1) != 2) say("marker broken\n");
    for (size_t index = 0; index < sizeof targets / sizeof targets[0]; ++index) {
        walk_one(targets[index].name, targets[index].symbol);
    }
    if (output_size > 0 && output[output_size - 1] == '\n') output[--output_size] = '\0';
    return (*env)->NewStringUTF(env, output);
}
