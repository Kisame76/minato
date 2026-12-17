// The module walk test's library: finds the process's modules by the in-memory routes a resolver takes without a
// syscall, as code that hashes module and symbol names with FNV-1a 64 does, and reports in forms and agreements only
// (never a path, an address or a count that differs between builds):
//   1. dl_iterate_phdr: the first entry, and per module of a fixed list (the program, linker64, the vdso, libc, libdl,
//      libm, liblog, libsigchain, libart and itself) whether it is listed, an ELF header at its base, its dynamic
//      tags and its soname, whether their pointers are link-time or absolute, and a scan of its whole symbol table that
//      finds a known symbol by the FNV-1a 64 of its name, against dlsym;
//   2. the auxiliary vector: AT_BASE (linker64) and AT_SYSINFO_EHDR (the vdso) against those entries; the program's
//      PT_DYNAMIC through AT_PHDR, its DT_DEBUG, the r_debug it points to and the link_map list from there: whether it
//      ends, whether its back links agree, and per module of the list its l_addr and l_ld against dl_iterate_phdr;
//   3. dlsym of _r_debug, and dladdr of malloc, of its own function and of the linker64 symbol the scan found;
//   4. which module gives this library sigaction and signal (libsigchain interposes them in an app with ART);
//   5. a SIGSEGV it causes itself under a handler of its own: leaving the handler by siglongjmp, and returning from it
//      with the context changed;
//   6. the line of /proc/self/maps at linker64's base: the file mapped there, by its name's form; and whether the
//      vdso's lines map no file (device, inode and offset 0), as Linux's special mapping has none.
// Every read of memory the routes find goes through process_vm_readv, so that a wrong pointer fails a call instead of
// faulting.
#define _GNU_SOURCE  // process_vm_readv
#include <dlfcn.h>
#include <elf.h>
#include <errno.h>
#include <jni.h>
#include <link.h>
#include <setjmp.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/auxv.h>
#include <sys/uio.h>
#include <ucontext.h>
#include <unistd.h>

__attribute__((visibility("default"), noinline)) int module_walk_marker(int value) { return value + 1; }

// The modules looked at, by the base name of their path, with a symbol each one defines (none for the program).
static const struct {
    const char *name;
    const char *symbol;
} modules[] = {
    {"app_process64", NULL},
    {"linker64", "__loader_dlopen"},
    {"[vdso]", "__kernel_clock_gettime"},
    {"libc.so", "malloc"},
    {"libdl.so", "dlopen"},
    {"libm.so", "sin"},
    {"liblog.so", "__android_log_print"},
    {"libsigchain.so", "AddSpecialSignalHandlerFn"},
    {"libart.so", "JNI_CreateJavaVM"},
    {"libmodule-walk-test.so", "module_walk_marker"},
};
#define MODULE_COUNT (sizeof modules / sizeof modules[0])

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

// A string of this process at `address` into `out` (at most `size` - 1 bytes, read 64 bytes at a time, and a byte at
// a time where that fails, so that a string at the end of a mapping reads): 1, 0 when it does not end in time (a C++
// name may be longer than any name looked for), -1 when a byte is not readable.
static int peek_string(uintptr_t address, char *out, size_t size) {
    size_t index = 0;
    while (index + 1 < size) {
        size_t chunk = size - 1 - index < 64 ? size - 1 - index : 64;
        if (peek(address + index, &out[index], chunk) != 0) {
            chunk = 1;
            if (peek(address + index, &out[index], 1) != 0) return -1;
        }
        for (size_t at = index; at < index + chunk; ++at) {
            if (out[at] == '\0') return 1;
        }
        index += chunk;
    }
    return 0;
}

static uint64_t fnv1a64(const char *text) {
    uint64_t hash = 0xcbf29ce484222325ULL;
    for (const unsigned char *at = (const unsigned char *)text; *at != '\0'; ++at) {
        hash ^= *at;
        hash *= 0x100000001b3ULL;
    }
    return hash;
}

static const char *base_name(const char *path) {
    const char *slash = strrchr(path, '/');
    return slash != NULL ? slash + 1 : path;
}

// The form of a module's name, as Android's forms go.
static const char *form_of(const char *path) {
    if (path == NULL || path[0] == '\0') return "empty";
    if (path[0] == '[') return "bracketed";
    if (strchr(path, '/') == NULL) return "bare";
    if (strstr(path, ".apk!/") != NULL) return "apk";
    if (strncmp(path, "/data/app/", 10) == 0) return strstr(path, "/lib/arm64/") != NULL ? "app" : "other";
    if (strncmp(path, "/system/", 8) == 0) return "system";
    if (strncmp(path, "/apex/", 6) == 0) return "apex";
    return "other";
}

// The module of `modules` whose base name hashes as `path`'s, by FNV-1a 64 as such code compares them; -1 for none.
static int module_index(const char *path) {
    if (path == NULL) return -1;
    const uint64_t hash = fnv1a64(base_name(path));
    for (size_t index = 0; index < MODULE_COUNT; ++index) {
        if (fnv1a64(modules[index].name) == hash) return (int)index;
    }
    return -1;
}

// What dl_iterate_phdr gave for one module.
struct Entry {
    bool listed;
    char name[512];
    uintptr_t base;
    const ElfW(Phdr) *phdr;
    ElfW(Half) phnum;
    uintptr_t symbol_address;  // where the scan found the module's symbol, 0 if it did not
};

static struct Entry entries[MODULE_COUNT];
static char first_name[512];
static bool first_seen;

static int collect(struct dl_phdr_info *info, size_t size, void *data) {
    (void)size;
    (void)data;
    if (!first_seen) {
        first_seen = true;
        snprintf(first_name, sizeof first_name, "%s", info->dlpi_name != NULL ? info->dlpi_name : "");
    }
    const int index = module_index(info->dlpi_name);
    if (index < 0 || entries[index].listed) return 0;
    struct Entry *entry = &entries[index];
    entry->listed = true;
    snprintf(entry->name, sizeof entry->name, "%s", info->dlpi_name);
    entry->base = (uintptr_t)info->dlpi_addr;
    entry->phdr = info->dlpi_phdr;
    entry->phnum = info->dlpi_phnum;
    return 0;
}

// A module's dynamic section as such code finds it: the tables' values and the link-time end of its image, which
// tells a link-time pointer (below it, to add the base to) from an absolute one.
struct Dynamic {
    bool found;
    uintptr_t at;  // the section's address
    uint64_t image_end;
    uint64_t strtab, symtab, gnu_hash, hash, versym, soname, debug;
    bool has_strtab, has_symtab, has_gnu_hash, has_hash, has_versym, has_soname, has_debug;
};

static bool read_dynamic(uintptr_t base, const ElfW(Phdr) *phdr, ElfW(Half) phnum, struct Dynamic *out) {
    memset(out, 0, sizeof *out);
    uintptr_t dynamic = 0;
    for (ElfW(Half) index = 0; index < phnum; ++index) {
        ElfW(Phdr) header;
        if (peek((uintptr_t)&phdr[index], &header, sizeof header) != 0) return false;
        if (header.p_type == PT_LOAD && header.p_vaddr + header.p_memsz > out->image_end) {
            out->image_end = header.p_vaddr + header.p_memsz;
        }
        if (header.p_type == PT_DYNAMIC) dynamic = base + header.p_vaddr;
    }
    if (dynamic == 0) return true;
    out->found = true;
    out->at = dynamic;
    for (int index = 0; index < 1024; ++index) {
        ElfW(Dyn) entry;
        if (peek(dynamic + (uintptr_t)index * sizeof entry, &entry, sizeof entry) != 0) return false;
        if (entry.d_tag == DT_NULL) break;
        const uint64_t value = entry.d_un.d_val;
        switch (entry.d_tag) {
            case DT_STRTAB: out->strtab = value, out->has_strtab = true; break;
            case DT_SYMTAB: out->symtab = value, out->has_symtab = true; break;
            case DT_GNU_HASH: out->gnu_hash = value, out->has_gnu_hash = true; break;
            case DT_HASH: out->hash = value, out->has_hash = true; break;
            case DT_VERSYM: out->versym = value, out->has_versym = true; break;
            case DT_SONAME: out->soname = value, out->has_soname = true; break;
            case DT_DEBUG: out->debug = value, out->has_debug = true; break;
            default: break;
        }
    }
    return true;
}

// "link-time", "absolute" or "mixed": how the pointers of the tables a module has are given.
static const char *pointer_form(const struct Dynamic *dynamic) {
    const uint64_t values[] = {dynamic->strtab, dynamic->symtab, dynamic->gnu_hash, dynamic->hash, dynamic->versym};
    const bool present[] = {dynamic->has_strtab, dynamic->has_symtab, dynamic->has_gnu_hash, dynamic->has_hash,
                            dynamic->has_versym};
    int link_time = 0, absolute = 0;
    for (size_t index = 0; index < sizeof values / sizeof values[0]; ++index) {
        if (!present[index]) continue;
        if (values[index] < dynamic->image_end) ++link_time; else ++absolute;
    }
    if (absolute == 0) return "link-time";
    return link_time == 0 ? "absolute" : "mixed";
}

static uintptr_t pointer(const struct Dynamic *dynamic, uintptr_t base, uint64_t value) {
    return value < dynamic->image_end ? base + (uintptr_t)value : (uintptr_t)value;
}

// The number of symbols in the table, from the GNU hash table (the end of its last chain) or the SysV one (nchain);
// 0 when neither reads.
static uint32_t symbol_count(const struct Dynamic *dynamic, uintptr_t base) {
    if (dynamic->has_hash) {
        uint32_t header[2];
        if (peek(pointer(dynamic, base, dynamic->hash), header, sizeof header) == 0) return header[1];
    }
    if (!dynamic->has_gnu_hash) return 0;
    const uintptr_t table = pointer(dynamic, base, dynamic->gnu_hash);
    uint32_t header[4];  // nbucket, symoffset, bloom_size, bloom_shift
    if (peek(table, header, sizeof header) != 0 || header[0] == 0) return 0;
    const uintptr_t buckets = table + sizeof header + (uintptr_t)header[2] * sizeof(uint64_t);
    const uintptr_t chains = buckets + (uintptr_t)header[0] * sizeof(uint32_t);
    uint32_t last = 0;
    for (uint32_t bucket = 0; bucket < header[0]; ++bucket) {
        uint32_t index = 0;
        if (peek(buckets + (uintptr_t)bucket * sizeof index, &index, sizeof index) != 0) return 0;
        if (index > last) last = index;
    }
    if (last < header[1]) return header[1];
    for (int steps = 0; steps < 1000000; ++steps, ++last) {
        uint32_t chained = 0;
        if (peek(chains + (uintptr_t)(last - header[1]) * sizeof chained, &chained, sizeof chained) != 0) return 0;
        if ((chained & 1) != 0) return last + 1;
    }
    return 0;
}

// Scans the whole symbol table for `symbol` by the FNV-1a 64 of each defined symbol's name: "found" (its address in
// `found`), "missing", "unreadable" (a symbol or a name that does not read) or "no table".
static const char *fnv_scan(const struct Dynamic *dynamic, uintptr_t base, const char *symbol, uintptr_t *found) {
    if (!dynamic->has_symtab || !dynamic->has_strtab) return "no table";
    const uint32_t count = symbol_count(dynamic, base);
    if (count == 0) return "unreadable";
    const uint64_t wanted = fnv1a64(symbol);
    const uintptr_t symtab = pointer(dynamic, base, dynamic->symtab), strtab = pointer(dynamic, base, dynamic->strtab);
    for (uint32_t index = 1; index < count; ++index) {
        ElfW(Sym) entry;
        if (peek(symtab + (uintptr_t)index * sizeof entry, &entry, sizeof entry) != 0) return "unreadable";
        if (entry.st_shndx == SHN_UNDEF || entry.st_name == 0) continue;
        char name[256];
        const int read = peek_string(strtab + entry.st_name, name, sizeof name);
        if (read < 0) return "unreadable";
        if (read == 0 || fnv1a64(name) != wanted) continue;  // a longer name is none looked for
        *found = base + (uintptr_t)entry.st_value;
        return "found";
    }
    return "missing";
}

static bool elf_at(uintptr_t address) {
    unsigned char magic[SELFMAG];
    return address != 0 && peek(address, magic, sizeof magic) == 0 && memcmp(magic, ELFMAG, SELFMAG) == 0;
}

static void walk_list(void) {
    dl_iterate_phdr(collect, NULL);
    const int first = module_index(first_name);
    say("list first: %s %s\n", first >= 0 ? modules[first].name : "other", form_of(first_name));
    for (size_t index = 0; index < MODULE_COUNT; ++index) {
        const struct Entry *entry = &entries[index];
        if (!entry->listed) {
            say("%s: not listed\n", modules[index].name);
            continue;
        }
        struct Dynamic dynamic;
        const bool read = read_dynamic(entry->base, entry->phdr, entry->phnum, &dynamic);
        char tags[128] = "";
        if (dynamic.has_strtab) strcat(tags, " STRTAB");
        if (dynamic.has_symtab) strcat(tags, " SYMTAB");
        if (dynamic.has_gnu_hash) strcat(tags, " GNU_HASH");
        if (dynamic.has_hash) strcat(tags, " HASH");
        if (dynamic.has_versym) strcat(tags, " VERSYM");
        if (dynamic.has_soname) strcat(tags, " SONAME");
        if (dynamic.has_debug) strcat(tags, " DEBUG");
        say("%s: listed %s, elf %s, dynamic %s,%s, pointers %s\n", modules[index].name, form_of(entry->name),
            elf_at(entry->base) ? "yes" : "no", !read ? "unreadable" : dynamic.found ? "yes" : "none",
            tags[0] != '\0' ? tags : " no tags", dynamic.found ? pointer_form(&dynamic) : "-");
        if (dynamic.has_soname && dynamic.has_strtab) {
            // The name a walk that hashes sonames finds: Linux's vDSO answers linux-vdso.so.1, linker64 ld-android.so.
            char soname[128];
            const int ended = peek_string(pointer(&dynamic, entry->base, dynamic.strtab) + dynamic.soname, soname,
                                          sizeof soname);
            say("%s: soname %s\n", modules[index].name, ended == 1 ? soname : ended == 0 ? "(long)" : "(unreadable)");
        }
        if (modules[index].symbol == NULL || !dynamic.found) continue;
        // dlsym through a handle where the app's namespace opens the module; the vdso and the linker it does not.
        void *handle = dlopen(entry->name, RTLD_NOW | RTLD_NOLOAD);
        void *expected = handle != NULL ? dlsym(handle, modules[index].symbol) : NULL;
        uintptr_t found = 0;
        const char *scan = fnv_scan(&dynamic, entry->base, modules[index].symbol, &found);
        entries[index].symbol_address = found;
        const char *against = strcmp(scan, "found") != 0 ? "" : expected == NULL ? ", no dlsym"
                              : found == (uintptr_t)expected ? ", dlsym's" : ", not dlsym's";
        say("%s: fnv scan %s %s%s\n", modules[index].name, modules[index].symbol, scan, against);
        if (handle != NULL) dlclose(handle);
    }
}

// The base of the auxiliary vector's `type` against a listed module: "zero", "<module> entry", "elf unlisted" or
// "not elf".
static void say_auxv(const char *label, unsigned long type, size_t module) {
    const uintptr_t value = (uintptr_t)getauxval(type);
    if (value == 0) {
        say("auxv %s: zero\n", label);
    } else if (entries[module].listed && entries[module].base == value) {
        say("auxv %s: %s entry, elf %s\n", label, modules[module].name, elf_at(value) ? "yes" : "no");
    } else {
        say("auxv %s: %s\n", label, elf_at(value) ? "elf unlisted" : "not elf");
    }
}

static void walk_debug(void) {
    say_auxv("AT_BASE", AT_BASE, 1);
    say_auxv("AT_SYSINFO_EHDR", AT_SYSINFO_EHDR, 2);
    const uintptr_t phdr = (uintptr_t)getauxval(AT_PHDR);
    const size_t phnum = (size_t)getauxval(AT_PHNUM);
    say("auxv AT_PHDR: %s\n", entries[0].listed && (uintptr_t)entries[0].phdr == phdr ? "program entry's" : "other");
    uintptr_t bias = 0;
    bool have_bias = false;
    for (size_t index = 0; index < phnum && index < 64; ++index) {
        ElfW(Phdr) header;
        if (peek(phdr + index * sizeof header, &header, sizeof header) != 0) break;
        if (header.p_type == PT_PHDR) bias = phdr - header.p_vaddr, have_bias = true;
    }
    struct Dynamic program;
    if (!have_bias || !read_dynamic(bias, (const ElfW(Phdr) *)phdr, (ElfW(Half))phnum, &program) || !program.found) {
        say("program DT_DEBUG: no dynamic section\n");
        return;
    }
    say("program DT_DEBUG: %s\n", !program.has_debug ? "absent" : program.debug == 0 ? "zero" : "set");
    void *symbol = dlsym(RTLD_DEFAULT, "_r_debug");
    say("dlsym _r_debug: %s\n", symbol == NULL                                 ? "null"
                                : program.has_debug && (uintptr_t)symbol == program.debug ? "DT_DEBUG's"
                                                                                         : "other");
    if (!program.has_debug || program.debug == 0) return;
    struct r_debug debug;
    if (peek((uintptr_t)program.debug, &debug, sizeof debug) != 0) {
        say("r_debug: unreadable\n");
        return;
    }
    const uintptr_t at_base = (uintptr_t)getauxval(AT_BASE);
    say("r_debug: version %d, state %d, map %s, brk %s, ldbase %s\n", debug.r_version, (int)debug.r_state,
        debug.r_map != NULL ? "set" : "null", debug.r_brk != 0 ? "set" : "zero",
        debug.r_ldbase == 0 ? "zero" : debug.r_ldbase == at_base ? "AT_BASE" : "other");
    bool seen[MODULE_COUNT] = {false};
    uintptr_t node = (uintptr_t)debug.r_map, previous = 0;
    int steps = 0;
    bool back_links = true;
    const char *end = "ends";
    char first[512] = "";
    for (; node != 0; ++steps) {
        if (steps >= 4096) {
            end = "does not end";
            break;
        }
        struct link_map map;
        if (peek(node, &map, sizeof map) != 0) {
            end = "unreadable";
            break;
        }
        if ((uintptr_t)map.l_prev != previous) back_links = false;
        char name[512] = "";
        if (map.l_name != NULL && peek_string((uintptr_t)map.l_name, name, sizeof name) != 1) name[0] = '\0';
        if (steps == 0) snprintf(first, sizeof first, "%s", name);
        const int index = module_index(name);
        if (index >= 0 && !seen[index]) {
            seen[index] = true;
            const struct Entry *entry = &entries[index];
            struct Dynamic dynamic = {0};
            if (entry->listed) read_dynamic(entry->base, entry->phdr, entry->phnum, &dynamic);
            say("link_map %s: addr %s, ld %s\n", modules[index].name,
                !entry->listed ? "unlisted" : (uintptr_t)map.l_addr == entry->base ? "same" : "differs",
                !entry->listed || !dynamic.found ? "-" : (uintptr_t)map.l_ld == dynamic.at ? "same" : "differs");
        }
        previous = node;
        node = (uintptr_t)map.l_next;
    }
    const int first_index = module_index(first);
    say("link_map: %s, back links %s, first %s %s\n", end, back_links ? "agree" : "disagree",
        first_index >= 0 ? modules[first_index].name : "other", form_of(first));
    for (size_t index = 0; index < MODULE_COUNT; ++index) {
        if (!seen[index]) say("link_map %s: not in the list\n", modules[index].name);
    }
}

static void say_dladdr(const char *label, void *address, size_t module, const char *symbol) {
    Dl_info info;
    if (dladdr(address, &info) == 0) {
        say("dladdr %s: none\n", label);
        return;
    }
    const int index = module_index(info.dli_fname);
    say("dladdr %s: %s %s, base %s, symbol %s\n", label, index >= 0 ? modules[index].name : "other",
        form_of(info.dli_fname),
        entries[module].listed && (uintptr_t)info.dli_fbase == entries[module].base ? "the entry's" : "other",
        info.dli_sname == NULL ? "null" : strcmp(info.dli_sname, symbol) == 0 ? "same" : "other");
}

// The line of /proc/self/maps whose range holds a listed module's base: the module its path names and the path's form.
static void say_maps(const char *label, size_t module) {
    if (!entries[module].listed) {
        say("maps %s: not listed\n", label);
        return;
    }
    FILE *maps = fopen("/proc/self/maps", "re");
    if (maps == NULL) {
        say("maps %s: unreadable\n", label);
        return;
    }
    char line[1024];
    bool found = false, starts = false;
    while (!found && fgets(line, sizeof line, maps) != NULL) {
        unsigned long begin, end;
        int name_at = 0;
        if (sscanf(line, "%lx-%lx %*s %*s %*s %*s %n", &begin, &end, &name_at) != 2 || name_at == 0) continue;
        if (entries[module].base < begin || entries[module].base >= end) continue;
        line[strcspn(line, "\n")] = '\0';
        memmove(line, line + name_at, strlen(line + name_at) + 1);
        found = true;
        starts = begin == entries[module].base;
    }
    fclose(maps);
    if (!found) {
        say("maps %s: no line\n", label);
        return;
    }
    const int index = module_index(line);
    say("maps %s: %s %s, %s\n", label, index >= 0 ? modules[index].name : "other", form_of(line),
        starts ? "starts at the base" : "starts below the base");
}

// Whether /proc/self/maps has [vdso] lines and each maps no file: device, inode and offset 0.
static void say_vdso_maps(void) {
    FILE *maps = fopen("/proc/self/maps", "re");
    if (maps == NULL) {
        say("maps [vdso]: unreadable\n");
        return;
    }
    char line[1024];
    int lines = 0, of_no_file = 0;
    while (fgets(line, sizeof line, maps) != NULL) {
        unsigned long long offset, inode;
        unsigned device_major, device_minor;
        int name_at = 0;
        const int fields = sscanf(line, "%*x-%*x %*s %llx %x:%x %llu %n", &offset, &device_major, &device_minor, &inode,
                                  &name_at);
        if (fields != 4 || name_at == 0) {
            continue;
        }
        line[strcspn(line, "\n")] = '\0';
        if (strcmp(line + name_at, "[vdso]") != 0) continue;
        ++lines;
        if (offset == 0 && device_major == 0 && device_minor == 0 && inode == 0) ++of_no_file;
    }
    fclose(maps);
    say("maps [vdso]: %s\n", lines == 0 ? "no line" : of_no_file == lines ? "of no file" : "of a file");
}

// Which module gives this library `address`, a function it calls through its own GOT.
static void say_provider(const char *label, void *address) {
    Dl_info info;
    const int index = dladdr(address, &info) != 0 ? module_index(info.dli_fname) : -1;
    say("%s from %s\n", label, index >= 0 ? modules[index].name : dladdr(address, &info) != 0 ? "other" : "none");
}

// A probe of an address no arm64 layout maps (above 48 bits), as a guarded resolver reads one.
static const uintptr_t probe_address = 0x2000000000018ULL;
static sigjmp_buf probe_jump;
static volatile int probe_code;
static volatile bool probe_address_same;

static void probe_jump_handler(int signal, siginfo_t *info, void *context) {
    (void)signal;
    (void)context;
    probe_code = info->si_code;
    probe_address_same = (uintptr_t)info->si_addr == probe_address;
    siglongjmp(probe_jump, 1);
}

static void probe_resume_handler(int signal, siginfo_t *info, void *context) {
    (void)signal;
    ucontext_t *ucontext = context;
    probe_code = info->si_code;
    probe_address_same = (uintptr_t)info->si_addr == probe_address;
    ucontext->uc_mcontext.regs[0] = 0x5eed;  // the faulting load's destination
    ucontext->uc_mcontext.pc += 4;
}

static void walk_probe(void) {
    struct sigaction action = {0}, old;
    action.sa_sigaction = probe_jump_handler;
    action.sa_flags = SA_SIGINFO;
    sigemptyset(&action.sa_mask);
    if (sigaction(SIGSEGV, &action, &old) != 0) {
        say("probe: sigaction %d\n", errno);
        return;
    }
    probe_code = 0;
    if (sigsetjmp(probe_jump, 1) == 0) {
        (void)*(volatile uint64_t *)probe_address;
        say("probe siglongjmp: no fault\n");
    } else {
        say("probe siglongjmp: SIGSEGV code %d, address %s, back\n", probe_code, probe_address_same ? "same" : "other");
    }
    action.sa_sigaction = probe_resume_handler;
    sigaction(SIGSEGV, &action, NULL);
    probe_code = 0;
    uint64_t value = 0;
    __asm__ volatile("mov x0, xzr\n\tldr x0, [%1]\n\tmov %0, x0" : "=r"(value) : "r"(probe_address) : "x0", "memory");
    say("probe resume: SIGSEGV code %d, address %s, value %s\n", probe_code, probe_address_same ? "same" : "other",
        value == 0x5eed ? "the handler's" : "other");
    sigaction(SIGSEGV, &old, NULL);
}

JNIEXPORT jstring JNICALL Java_io_github_kisame76_minato_test_modulewalk_ModuleWalkApplication_walk(JNIEnv *env,
                                                                                                    jclass type) {
    (void)type;
    output_size = 0;
    output[0] = '\0';
    walk_list();
    walk_debug();
    say_dladdr("malloc", (void *)malloc, 3, "malloc");
    say_dladdr("own", (void *)module_walk_marker, 9, "module_walk_marker");
    say_dladdr("linker", (void *)entries[1].symbol_address, 1, "__loader_dlopen");
    say_maps("linker", 1);
    say_vdso_maps();
    say_provider("sigaction", (void *)sigaction);
    say_provider("signal", (void *)signal);
    walk_probe();
    if (output_size > 0 && output[output_size - 1] == '\n') output[output_size - 1] = '\0';
    return (*env)->NewStringUTF(env, output);
}
