#include "dl.h"

#include "APKRuntime/apkrt.h"
#include "crash_report.h"
#include "guest_call.h"
#include "loader_syscalls.h"
#include "process_exit.h"
#include "session.h"
#include "signals.h"
#include "sys_cpu.h"
#include "vfs.h"

#include <fcntl.h>
#include <sys/mman.h>
#include <sys/param.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <format>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <span>
#include <utility>
#include <vector>

namespace apkrt::dl {
namespace {

using linker::Object;
using loader::LoadError;

// dlfcn.h on Android arm64.
constexpr int rtld_noload = 0x4;
constexpr int rtld_global = 0x100;
void *const rtld_default = nullptr;
void *const rtld_next = reinterpret_cast<void *>(~std::uintptr_t{0});

constexpr std::uint32_t pt_load = 1;
constexpr unsigned stt_tls = 6;
constexpr std::size_t max_objects = 1024;
constexpr int linux_enoent = 2;

// <link.h>'s link_map and r_debug as bionic lays them out on arm64: linker64's list of loaded objects for debuggers,
// which a program reaches through its DT_DEBUG.
struct GuestLinkMap {
    std::uint64_t l_addr;  // the load bias
    const char *l_name;    // linker64's realpath
    const void *l_ld;      // the dynamic section
    GuestLinkMap *l_next;
    GuestLinkMap *l_prev;
};
struct GuestRDebug {
    std::int32_t r_version;
    GuestLinkMap *r_map;
    std::uint64_t r_brk;
    std::int32_t r_state;  // RT_CONSISTENT 0, RT_ADD 1
    std::uint64_t r_ldbase;
};
static_assert(sizeof(GuestLinkMap) == 40 && offsetof(GuestLinkMap, l_prev) == 32);
static_assert(sizeof(GuestRDebug) == 40 && offsetof(GuestRDebug, r_state) == 24 &&
              offsetof(GuestRDebug, r_ldbase) == 32);
constexpr std::int32_t rt_consistent = 0;
constexpr std::int32_t rt_add = 1;
// ld-android.so's realpath in the list: linker64's, the program's PT_INTERP (linker_main: solinker->set_realpath).
constexpr char linker_path[] = "/system/bin/linker64";
// ld-android.so's file in /proc/self/maps: the kernel maps linker64 through PT_INTERP's link into the ART module, and
// the maps line names the file it found.
constexpr char linker_file[] = "/apex/com.android.runtime/bin/linker64";

// Where linker64 looks for a library by name after LD_LIBRARY_PATH, for a program in
// /data/local/tmp: the default namespace of linkerconfig's [unrestricted] section (Android 15).
constexpr std::string_view default_library_paths[] = {"/system/lib64", "/system_ext/lib64", "/odm/lib64",
                                                      "/vendor/lib64", "/product/lib64"};

// The same for a program of the system's bin folders, app_process64 among them: the default namespace of the
// [system] section, which an app on Android 15's emulator sees as java.library.path.
constexpr std::string_view system_default_library_paths[] = {"/system/lib64", "/system_ext/lib64"};

// The folders whose programs linkerconfig runs in the [system] section.
constexpr std::string_view system_section_programs[] = {"/system/bin/", "/system/xbin/", "/system_ext/bin/"};

// The libraries that linkerconfig's [system] section links from the default namespace, that of a program
// outside the APEXes, to com_android_art and com_android_i18n (/linkerconfig/ld.config.txt on Android 15). They
// resolve in ART's folder, after the default directories. ICU's libraries live with ART's there, in
// com_android_art, not in com_android_i18n: ADR-0040 decision 2's departure.
constexpr std::string_view art_libraries = "/apex/com.android.art/lib64";
constexpr std::string_view linked_to_art[] = {"libdexfile.so", "libjdwp.so", "libnativebridge.so",
                                              "libnativehelper.so", "libnativeloader.so", "libsigchain.so",
                                              // com_android_i18n's on Android
                                              "libandroidicu.so", "libicu.so", "libicui18n.so", "libicuuc.so"};

// The JNI libraries of an APEX's own jars, which linkerconfig takes from the APEX's manifest into
// /linkerconfig/apex.libraries.config.txt: Android 15's for the namespaces Minato has, without com_android_art's
// libartservice.so, which Minato does not ship.
constexpr std::pair<std::string_view, std::string_view> apex_jni_libraries[] = {
    {"com_android_conscrypt", "libjavacrypto.so"}};

// What com_android_art's libraries take from the default namespace: bionic's and libz.so, which Android's ART
// APEX holds itself and Minato's guest system has in /system/lib64 (ADR-0040 decision 2; the departure for
// libz.so). And what Conscrypt's libjavacrypto.so takes from it.
constexpr std::string_view art_needs[] = {"libc.so", "libm.so", "libdl.so", "libdl_android.so", "liblog.so",
                                          "libz.so"};
constexpr std::string_view conscrypt_needs[] = {"libc.so", "libm.so", "libdl.so", "liblog.so"};

// The exempt list of linker.cpp at the tag (is_exempt_lib): private system libraries that an app below target SDK
// 24 may still load, with a warning.
constexpr std::string_view exempt_libraries[] = {"libandroid_runtime.so", "libbinder.so", "libcrypto.so",
                                                 "libcutils.so", "libexpat.so", "libgui.so", "libmedia.so",
                                                 "libnativehelper.so", "libssl.so", "libstagefright.so",
                                                 "libsqlite.so", "libui.so", "libutils.so"};
constexpr std::string_view bionic_changes =
    "https://android.googlesource.com/platform/bionic/+/main/android-changes-for-ndk-developers.md";

// Android 15 keeps libc.so, libm.so and libdl.so in the runtime APEX and has symlinks to them in
// /system/lib64; linker64 names a library by its real path.
constexpr std::pair<std::string_view, std::string_view> system_links[] = {
    {"/system/lib64/libc.so", "/apex/com.android.runtime/lib64/bionic/libc.so"},
    {"/system/lib64/libm.so", "/apex/com.android.runtime/lib64/bionic/libm.so"},
    {"/system/lib64/libdl.so", "/apex/com.android.runtime/lib64/bionic/libdl.so"},
};

struct Namespace;

struct Library {
    Object object;
    std::filesystem::path container;  // tells one file from another, as linker64's inode does
    std::vector<Library *> needed;    // its DT_NEEDED, in order
    Library *group_root = nullptr;    // the program, or the library dlopen loaded it with
    bool global = false;              // RTLD_GLOBAL, or loaded with the program
    bool linked = false;              // relocated and listed
    Namespace *ns = nullptr;          // the namespace it was loaded into, its primary one (ADR-0040)
    int target_sdk = 10000;           // the app's target SDK version when dlopen loaded it (target_sdk_version_)
};

/// A link of a namespace to another, for some sonames or all (android_namespace_link_t).
struct NamespaceLink {
    Namespace *to;
    std::set<std::string> sonames;
    bool all = false;

    bool accessible(std::string_view soname) const {
        return all || sonames.contains(std::string(soname));
    }
};

/// A linker namespace as linker64 keeps one (android_namespace_t, ADR-0040 decision 1): where it looks for a
/// library by name, where an isolated one may load a file besides, the libraries it holds, and its links.
struct Namespace {
    std::string name;
    bool isolated = false;
    bool exempt_list = false;  // ANDROID_NAMESPACE_TYPE_EXEMPT_LIST_ENABLED
    std::vector<std::string> ld_library_paths;
    std::vector<std::string> default_library_paths;
    std::vector<std::string> permitted_paths;
    std::vector<Library *> libraries;  // its soinfo list, in load order
    std::vector<NamespaceLink> links;
};

/// Library containers (<file name>.dylib) the guest finds as the files of a directory.
struct Directory {
    std::string guest;
    std::filesystem::path host;
};

/// A library file the search found: its guest path, real as linker64 reports it, and its container.
struct Found {
    std::string path;
    std::filesystem::path container;
};

struct State {
    std::recursive_mutex mutex;  // linker64's g_dl_mutex is recursive: constructors may dlopen
    std::deque<Library> libraries;  // load order, the program first; a deque keeps handles stable
    // The namespaces, default, com_android_art and com_android_conscrypt first (ADR-0040 decision 2), then those
    // that libnativeloader creates; a deque keeps the handles stable.
    std::deque<Namespace> namespaces;
    // The anonymous namespace, once a namespace asked to be it (ANDROID_NAMESPACE_TYPE_ALSO_USED_AS_ANONYMOUS); the
    // default one until then, as linker64's g_anonymous_namespace.
    Namespace *anonymous = nullptr;
    std::vector<Directory> directories;
    std::vector<std::string> library_path;  // LD_LIBRARY_PATH as linker64 keeps it
    std::string program_name;               // argv[0], for linker64's messages
    apkrt_start_main_thread_function start_main_thread = nullptr;
    apkrt_register_tls_module_function register_tls = nullptr;
    void *(*tls_get_addr)(const std::uint64_t *index) = nullptr;
    linker::TlsResolvers tls_resolvers;
    apkrt_loader *loader = nullptr;
    std::uint64_t interpreter_base = 0;  // ld-android.so's bias, 0 without it
    std::uint64_t vdso_header = 0;       // libminato-vdso.so's ELF header ("[vdso]"), 0 without it
    apkrt_object entries[max_objects] = {};  // what dl_iterate_phdr lists
    // ld-android.so's _r_debug and its list, one node per entry, linked in linker64's order (add_to_debug_list).
    GuestRDebug *debug = nullptr;
    GuestLinkMap links[max_objects] = {};
    GuestLinkMap *debug_tail = nullptr;
    // The default namespace's default folders, joined with colons: ld-android.so's android_get_LD_LIBRARY_PATH.
    std::string default_library_path;
    std::size_t listed = 0;
    int argc = 0;
    char **argv = nullptr;
    char **envp = nullptr;
    // The FPS unlock's rate (ADR-0066), 0 for none, as the host set it before the program starts.
    int frame_rate_unlock = 0;
    // libminato-jsc.so's function (the JavaScriptCore switch), null when the system lacks the library.
    void (*jsc_set_environment)() = nullptr;
};

State &state() {
    static auto *instance = new State;  // lives as long as the process, like the objects
    return *instance;
}

// dlerror: one message per thread, as bionic keeps it; the size of bionic's dlerror buffer.
thread_local char error_message[512];
thread_local bool error_pending = false;

void set_error(std::string_view message) {
    std::snprintf(error_message, sizeof error_message, "%.*s", static_cast<int>(message.size()), message.data());
    error_pending = true;
}

std::string_view base_name(std::string_view path) {
    const auto slash = path.rfind('/');
    return slash == std::string_view::npos ? path : path.substr(slash + 1);
}

/// Folders separated by colons, as linker64 joins them for its messages.
std::string joined(const std::vector<std::string> &folders) {
    std::string text;
    for (const auto &folder : folders) text += (text.empty() ? "" : ":") + folder;
    return text;
}

/// The namespaces at the start (ADR-0040 decision 2), as linkerconfig's [system] section has them for a program
/// outside the APEXes on Android 15: default with LD_LIBRARY_PATH and the system's folders, linked to
/// com_android_art for linked_to_art's sonames; com_android_art and com_android_conscrypt isolated, each with its
/// APEX's lib64, linked to default for what their libraries need of the system's. The default namespace's folders are
/// the [system] section's for a program in the system's bin folders (`program`, its guest path), else [unrestricted]'s.
void make_namespaces(State &state, std::string_view program) {
    state.namespaces.clear();
    state.anonymous = nullptr;
    auto &system = state.namespaces.emplace_back(Namespace{.name = "default", .ld_library_paths = state.library_path});
    const bool system_section = std::ranges::any_of(
        system_section_programs, [&](std::string_view folder) { return program.starts_with(folder); });
    if (system_section) {
        for (const auto folder : system_default_library_paths) system.default_library_paths.emplace_back(folder);
    } else {
        for (const auto folder : default_library_paths) system.default_library_paths.emplace_back(folder);
    }
    state.default_library_path = joined(system.default_library_paths);
    auto &art = state.namespaces.emplace_back(Namespace{.name = "com_android_art", .isolated = true,
                                                        .default_library_paths = {std::string(art_libraries)}});
    auto &conscrypt = state.namespaces.emplace_back(Namespace{
        .name = "com_android_conscrypt", .isolated = true, .default_library_paths = {"/apex/com.android.conscrypt/lib64"}});
    system.links.push_back({.to = &art, .sonames = {std::begin(linked_to_art), std::end(linked_to_art)}});
    art.links.push_back({.to = &system, .sonames = {std::begin(art_needs), std::end(art_needs)}});
    conscrypt.links.push_back({.to = &system, .sonames = {std::begin(conscrypt_needs), std::end(conscrypt_needs)}});
}

/// The namespace a program starts in: an APEX's for a program in its bin, as linkerconfig gives a program of an APEX
/// its APEX's namespace on Android 15, else default. Another APEX than ART's and Conscrypt's gets one on its lib64,
/// named as libnativeloader names an APEX's, linked to default for every library.
Namespace &namespace_of_program(State &state, std::string_view path) {
    if (path.starts_with("/apex/com.android.art/bin/")) return state.namespaces[1];
    if (path.starts_with("/apex/com.android.conscrypt/bin/")) return state.namespaces[2];
    const auto module_end = path.starts_with("/apex/") ? path.find('/', 6) : std::string_view::npos;
    if (module_end == std::string_view::npos || !path.substr(module_end).starts_with("/bin/")) {
        return state.namespaces[0];
    }
    std::string name(path.substr(6, module_end - 6));
    std::ranges::replace(name, '.', '_');
    auto &space = state.namespaces.emplace_back(Namespace{
        .name = name, .isolated = true, .default_library_paths = {std::string(path.substr(0, module_end)) + "/lib64"}});
    space.links.push_back({.to = &state.namespaces[0], .all = true});
    return space;
}

/// A namespace's name as linker64's messages show it: the default one as "(default)".
std::string shown_name(const Namespace &space) {
    return space.name == "default" ? "(default)" : space.name;
}

/// Whether `library` answers to `name`: the name it was asked for or its soname, as linker64 compares sonames.
bool answers_to(const Library &library, std::string_view name) {
    const auto &object = library.object;
    return object.name == name || (!object.dynamic.soname.empty() && object.dynamic.soname == name);
}

/// A loaded library that `space` holds and that answers to `name`, as find_loaded_library_by_soname finds one
/// without opening a file, and with `through_links` one that a linked namespace holds, through a link that gives
/// the name. A name with a slash is a path, which a soname never is.
Library *loaded_in(Namespace &space, std::string_view name, bool through_links) {
    if (name.find('/') != std::string_view::npos) return nullptr;
    for (auto *library : space.libraries) {
        if (answers_to(*library, name)) return library;
    }
    if (!through_links) return nullptr;
    for (const auto &link : space.links) {
        if (!link.accessible(name)) continue;
        for (auto *library : link.to->libraries) {
            if (answers_to(*library, name)) return library;
        }
    }
    return nullptr;
}

/// A loaded library from this file, under whatever name and in whatever namespace: one file has one instance here
/// (ADR-0040 decision 6).
Library *loaded_from(State &state, const std::filesystem::path &container) {
    for (auto &library : state.libraries) {
        if (library.container == container) return &library;
    }
    return nullptr;
}

/// A loaded library from this file that `space` holds, and with `through_links` one that a linked namespace holds,
/// through a link that gives its soname, as linker64's find_loaded_library_by_inode finds one.
Library *loaded_from(Namespace &space, const std::filesystem::path &container, bool through_links) {
    for (auto *library : space.libraries) {
        if (library->container == container) return library;
    }
    if (!through_links) return nullptr;
    for (const auto &link : space.links) {
        for (auto *library : link.to->libraries) {
            const auto &soname = library->object.dynamic.soname;
            if (library->container == container && link.accessible(soname.empty() ? library->object.name : soname)) {
                return library;
            }
        }
    }
    return nullptr;
}

/// Whether `file` lies in `folder` itself (linker64's file_is_in_dir), or with `below` anywhere under it
/// (file_is_under_dir).
bool in_folder(std::string_view file, std::string_view folder, bool below) {
    if (!file.starts_with(folder) || file.size() <= folder.size() || file[folder.size()] != '/') return false;
    return below || file.find('/', folder.size() + 1) == std::string_view::npos;
}

/// Whether the library file at the real path `path` may load into `space`, as android_namespace_t::is_accessible
/// decides: into a namespace that is not isolated any file; into an isolated one a file in one of its folders, or
/// anywhere under one of its permitted paths.
bool accessible(const Namespace &space, std::string_view path) {
    if (!space.isolated) return true;
    for (const auto *folders : {&space.ld_library_paths, &space.default_library_paths}) {
        for (const auto &folder : *folders) {
            if (in_folder(path, folder, false)) return true;
        }
    }
    return std::ranges::any_of(space.permitted_paths, [&](const auto &folder) { return in_folder(path, folder, true); });
}

/// The app's target SDK version, which android_set_application_target_sdk_version keeps in ld-android.so's table;
/// __ANDROID_API_FUTURE__ until it is set.
int target_sdk_version(const State &state) {
    return state.loader != nullptr ? state.loader->target_sdk_version : 10000;
}

/// Whether the real path `path` is a system library: one in a folder of the default namespace (is_system_library).
bool system_library(const State &state, std::string_view path) {
    return std::ranges::any_of(state.namespaces[0].default_library_paths,
                               [&](const auto &folder) { return in_folder(path, folder, false); });
}

/// Whether a link of `space` gives `name`, a path by its file name (maybe_accessible_via_namespace_links).
bool linked_for(const Namespace &space, std::string_view name) {
    return std::ranges::any_of(space.links, [&](const NamespaceLink &link) { return link.accessible(base_name(name)); });
}

/// Whether the exempt list lets `space` load `name` (is_exempt_lib): below target SDK 24, a library that a system
/// library needs unless a link gives it, or one of the list, by its name or by its path in /system/lib64.
bool exempt(const State &state, const Namespace &space, std::string_view name, const Library *needed_by) {
    if (target_sdk_version(state) >= 24) return false;
    if (needed_by != nullptr && system_library(state, needed_by->object.shown_name())) return !linked_for(space, name);
    if (name.starts_with('/') && name.substr(0, name.rfind('/')) == "/system/lib64") name = base_name(name);
    return std::ranges::find(exempt_libraries, name) != std::end(exempt_libraries);
}

/// A line of linker64's log, with the tag "linker", in logcat's tag format as our liblog.so writes it to stderr.
void log_line(char priority, std::string_view text) {
    const auto line = std::format("{}/{:<8}: {}\n", priority, "linker", text);
    static_cast<void>(::write(STDERR_FILENO, line.data(), line.size()));
}

/// linker64's DL_WARN: the warning in the log, then on stderr.
void warn(std::string_view text) {
    log_line('W', text);
    const auto line = std::format("WARNING: linker: {}\n", text);
    static_cast<void>(::write(STDERR_FILENO, line.data(), line.size()));
}

/// The library file at the guest path `path` (in normal form), if a library directory holds it.
/// A path to where a system link points finds the file through the link.
// At process start the runtime runs one of two guest libc builds -- libc.so (scudo 128 MiB regions) or
// libc-bigregions.so (256 MiB) -- chosen by the address space it can reserve (ADR-0035 item 3). 256 MiB regions are
// taken only when the worst case fits (33 size-class regions of 256 MiB = 8.25 GiB, beside ART's 2 GiB heap window),
// so a game that needs a size class larger than 128 MiB runs with increased-memory-limit, while the 128 MiB build
// still fits the 7.84 GiB a SideStore free-account install has (ADR-0012, spike S2). MINATO_SCUDO_REGIONS (apk-run's
// --scudo-regions) forces the choice for the checks.
//
// The choice is logged once, before libc loads, but only when MINATO_LOADER_LOG is set: the line would otherwise
// land on the guest's stderr, which the fixture harness (tools/run-fixture.cmake) compares byte for byte, and it
// carries a machine-dependent address-space figure and appears in every run that loads libc. A real session sets
// MINATO_LOADER_LOG so the line reaches the session log beside liblog's other linker lines; the fixture harness
// leaves it unset, so the linker stays silent on a clean run as it already does for everything but warnings.
std::uint32_t scudo_region_log2() {
    static const std::uint32_t chosen = [] {
        const bool log_choice = ::getenv("MINATO_LOADER_LOG") != nullptr;
        constexpr std::uint64_t gib = std::uint64_t{1} << 30;
        constexpr std::uint64_t needed = std::uint64_t{33} * (std::uint64_t{256} << 20) + 2 * gib;  // 10.25 GiB
#ifndef NDEBUG
        // MINATO_SCUDO_REGIONS (apk-run's --scudo-regions) forces the choice for the checks; a test-only switch,
        // compiled out of a Release build so its string cannot exist there (release-debug-strings-check.sh).
        if (const char *forced = ::getenv("MINATO_SCUDO_REGIONS")) {
            const std::uint32_t log2 = std::string_view(forced) == "28" ? 28 : 27;
            if (log_choice) log_line('I', std::format("scudo regions {} MiB (forced)", log2 == 28 ? 256 : 128));
            return log2;
        }
#endif
        // The largest contiguous reservation available now (spike S2): step down from 16 GiB. A PROT_NONE,
        // MAP_NORESERVE mapping commits nothing, so this only probes the address space.
        std::uint64_t largest = 0;
        for (std::uint64_t size = std::uint64_t{16} * gib; size >= gib; size -= gib) {
            void *region = ::mmap(nullptr, size, PROT_NONE, MAP_PRIVATE | MAP_ANON | MAP_NORESERVE, -1, 0);
            if (region != MAP_FAILED) {
                ::munmap(region, size);
                largest = size;
                break;
            }
        }
        const std::uint32_t log2 = largest >= needed ? 28 : 27;
        if (log_choice)
            log_line('I', std::format("scudo regions {} MiB, address space {} GiB", log2 == 28 ? 256 : 128,
                                      largest / gib));
        return log2;
    }();
    return chosen;
}

std::optional<Found> library_at(const std::vector<Directory> &directories, std::string path) {
    std::string real = path;
    for (const auto &[link, target] : system_links) {
        if (path == link) real = target;
        if (path == target) path = link;
    }
    const auto slash = path.rfind('/');
    const auto directory = slash == 0 ? std::string("/") : path.substr(0, slash);
    auto file = path.substr(slash + 1) + ".dylib";
    // Run libc-bigregions.so's container in place of libc.so's when the address space allows 256 MiB scudo regions and
    // its container is staged beside libc's (ADR-0035 item 3). The guest still sees the library as libc.so: `real` is
    // unchanged, and the container's SONAME is libc.so.
    if (file == "libc.so.dylib" && scudo_region_log2() == 28) {
        for (const auto &entry : directories) {
            if (entry.guest == directory && std::filesystem::exists(entry.host / "libc-bigregions.so.dylib")) {
                file = "libc-bigregions.so.dylib";
                break;
            }
        }
    }
    for (const auto &entry : directories) {
        if (entry.guest == directory && std::filesystem::exists(entry.host / file)) return Found{real, entry.host / file};
    }
    return std::nullopt;
}

std::optional<Found> library_at(const State &state, std::string path) {
    return library_at(state.directories, std::move(path));
}

/// What the last sweep of make_library_files_folder did, for its line (log_library_folders_sweep).
struct SweepRecord {
    std::mutex mutex;
    bool swept = false;   // a sweep ran
    bool logged = false;  // its line went out
    sys_cpu::Swept counts;
};

SweepRecord &sweep_record() {
    static SweepRecord record;
    return record;
}

/// The runtime's folder of library files (offer_library_file): make_library_files_folder in the host's temporary
/// folder, made at the start (add_directory); removed at exit by the process that made it, when it exits through
/// exit().
const std::string &library_files_folder() {
    static const std::string made = [] {
        char temporary[PATH_MAX] = {};
        if (::confstr(_CS_DARWIN_USER_TEMP_DIR, temporary, sizeof temporary) == 0) return std::string();
        const std::string root = make_library_files_folder(temporary);
        if (!root.empty()) {
            static const std::string kept = root;  // for the exit handler
            static const pid_t maker = ::getpid();
            // A forked child inherits the handler: its exit leaves the folder to the process that made it.
            std::atexit([] {
                std::error_code ignored;
                if (::getpid() == maker) std::filesystem::remove_all(kept, ignored);
            });
        }
        return root;
    }();
    return made;
}

/// Writes `elf` into a new file at `path`, 0644 as Android's libraries are, its zeros past the segments as a hole;
/// false (and no file) when it cannot.
bool write_library_file(const std::string &path, const loader::ElfFile &elf) {
    const int file = ::open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0644);
    if (file < 0) return false;
    bool written = ::fchmod(file, 0644) == 0;  // whatever the umask took away
    for (std::size_t at = 0; written && at < elf.bytes.size();) {
        const auto count = ::write(file, elf.bytes.data() + at, elf.bytes.size() - at);
        if (count < 0 && errno == EINTR) continue;
        written = count > 0;
        if (written) at += static_cast<std::size_t>(count);
    }
    written = written && ::ftruncate(file, static_cast<off_t>(elf.size)) == 0;
    written = ::close(file) == 0 && written;
    if (!written) ::unlink(path.c_str());
    return written;
}

/// The library folders as offer_library_file sees them, and the files it has written: kept apart from State, so the
/// hook never waits for dl's lock, which a library's constructor holds while it may wait for a thread that opens a
/// library's file. Lock order: dl's lock, then this one; vfs's lock is never held around either.
struct LibraryFiles {
    std::mutex mutex;
    std::vector<Directory> directories;           // State::directories, copied as they are added
    std::map<std::string, std::string> written;  // container -> its file, "" for none
};

LibraryFiles &library_files() {
    static auto *files = new LibraryFiles;  // never destroyed: exit handlers and other threads may still look up
    return *files;
}

/// vfs's missing-library hook (vfs.h): when a library folder holds the container of the library at the guest path
/// `guest` (library_at, which takes the runtime APEX's names of libc.so, libm.so and libdl.so too), mounts there the
/// ELF file loader::elf_file makes of the container, so the guest opens, stats, reads and maps the library at the
/// path dl_iterate_phdr, dladdr and /proc/self/maps name, as Android has it. Each container's file is written once,
/// into library_files_folder(), and kept until exit; a container that gives no file is not tried again. A path no
/// library folder holds stays missing.
void offer_library_file(std::string_view guest) {
    auto &files = library_files();
    std::string file, container_path;
    {
        const std::lock_guard lock(files.mutex);
        const auto found = library_at(files.directories, std::string(guest));
        if (!found) return;
        const auto container = found->container.string();
        if (const auto known = files.written.find(container); known != files.written.end()) {
            file = known->second;
        } else {
            const auto &folder = library_files_folder();
            if (folder.empty()) return;
            try {
                const auto elf = loader::elf_file(container);
                file = std::format("{}/{}-{}", folder, files.written.size(), base_name(guest));
                if (!write_library_file(file, elf)) file.clear();
            } catch (const std::exception &) {  // LoadError, or no memory for the bytes
                file.clear();
            }
            files.written.emplace(container, file);
        }
        container_path = container;
    }
    if (file.empty()) return;
    // One file for the guest: the library's lines in /proc/self/maps give its container's device and inode
    // (proc.cpp), and so does every stat of this file.
    struct stat written{}, original{};
    if (::stat(file.c_str(), &written) == 0 && ::stat(container_path.c_str(), &original) == 0) {
        vfs::show_identity({written.st_dev, written.st_ino}, {original.st_dev, original.st_ino});
    }
    vfs::mount(guest, file);
}

/// Adds a library folder to State's and to offer_library_file's, and hands vfs the hook, once; with dl's lock held.
void add_directory(State &state, Directory directory) {
    state.directories.push_back(directory);
    auto &files = library_files();
    {
        const std::lock_guard lock(files.mutex);
        files.directories.push_back(std::move(directory));
    }
    // At the start, with the first library folder: the hook, and the folder of library files, whose sweep then runs at
    // every start, whether or not this run opens a library's file.
    static std::once_flag once;
    std::call_once(once, [] {
        static_cast<void>(library_files_folder());
        vfs::set_missing_library_hook(&offer_library_file);
    });
}

/// A library file on `space`'s folders, LD_LIBRARY_PATH's part first, as linker64's open_library_on_paths looks.
/// Every folder without the file is an open() that fails on Android and leaves ENOENT in errno; `missed` records it.
std::optional<Found> found_on_paths(const State &state, const Namespace &space, std::string_view name, bool &missed) {
    for (const auto *paths : {&space.ld_library_paths, &space.default_library_paths}) {
        for (const auto &directory : *paths) {
            if (auto found = library_at(state, std::format("{}/{}", directory, name))) return found;
            missed = true;
        }
    }
    return std::nullopt;
}

/// Where the search found a library: loaded already, or a file and the namespace to load it into; or why a file it
/// found may not load.
struct Located {
    Library *loaded = nullptr;
    std::optional<Found> found;
    Namespace *space = nullptr;
    std::string refused;
};

/// The file at the path `name` for `space`, as linker64's load_library takes a file it opened: an instance from it
/// that `space` holds or reaches through a link; else the file, when `space` may load it or the exempt list lets it,
/// with linker64's warning; else linker64's refusal, and the file through a link that gives its name, into the
/// linked namespace (find_library_in_linked_namespace). `requester` needs the library or calls dlopen for it.
Located locate_path(State &state, Namespace &space, std::string_view name, const Library *requester, bool needed,
                    bool &missed) {
    if (name.size() >= vfs::path_max) {  // linker64's open() of it answers ENAMETOOLONG: not found
        missed = true;
        return {};
    }
    auto found = library_at(state, vfs::absolute(name, vfs::working_directory()));
    if (!found) {
        missed = true;
        return {};
    }
    if (auto *loaded = loaded_from(space, found->container, true)) return {.loaded = loaded};
    if (accessible(space, found->path)) return {.found = std::move(found), .space = &space};
    const Library *needed_by = needed ? requester : nullptr;
    const auto by = requester != nullptr ? requester->object.shown_name() : std::string("(unknown)");
    if (exempt(state, space, name, needed_by)) {
        if (needed_by == nullptr || !system_library(state, needed_by->object.shown_name())) {
            warn(std::format("Warning: library \"{}\" (\"{}\") needed or dlopened by \"{}\" is not accessible by "
                             "namespace \"{}\" and will not work when the app moves to API level 24 or later ({}#{}) "
                             "(allowing for now because this app's target API level is still {})",
                             name, found->path, by, shown_name(space), bionic_changes,
                             "private-api-enforced-for-api-level-24", target_sdk_version(state)));
        }
        return {.found = std::move(found), .space = &space};
    }
    Located refused{.refused = std::format("library \"{}\" needed or dlopened by \"{}\" is not accessible for the "
                                           "namespace \"{}\"", name, by, shown_name(space))};
    if (!linked_for(space, name)) {
        log_line('E', std::format("library \"{}\" (\"{}\") needed or dlopened by \"{}\" is not accessible for the "
                                  "namespace: [name=\"{}\", ld_library_paths=\"{}\", default_library_paths=\"{}\", "
                                  "permitted_paths=\"{}\"]",
                                  name, found->path, by, shown_name(space), joined(space.ld_library_paths),
                                  joined(space.default_library_paths), joined(space.permitted_paths)));
    }
    for (const auto &link : space.links) {
        if (!link.accessible(base_name(name))) continue;
        if (auto *loaded = loaded_from(*link.to, found->container, false)) return {.loaded = loaded};
        if (accessible(*link.to, found->path)) return {.found = std::move(found), .space = link.to};
    }
    return refused;
}

/// Looks for a library as linker64's find_library_internal does in `space` (ADR-0040 decision 1). A name with a
/// slash is a path, taken as it is (against the working directory when relative), as locate_path takes it. A plain
/// name is a loaded library that `space` holds, or a linked namespace through a link that gives the name; else a
/// file on `space`'s folders; below target SDK 24 in a namespace with the exempt list one of the list on the default
/// namespace's folders, whose links then count instead; else one on a linked namespace's folders, through such a
/// link, which it loads into. `requester` needs the library (`needed`) or calls dlopen for it.
Located locate(State &state, Namespace &space, std::string_view name, const Library *requester, bool needed,
               bool &missed) {
    if (name.find('/') != std::string_view::npos) return locate_path(state, space, name, requester, needed, missed);
    if (auto *loaded = loaded_in(space, name, true)) return {.loaded = loaded};
    if (auto found = found_on_paths(state, space, name, missed)) return {.found = std::move(found), .space = &space};
    // find_library_internal asks the exempt list with the requester as needed_by, dlopen's caller included.
    Namespace *from = &space;
    if (space.exempt_list && exempt(state, space, name, requester)) {
        from = &state.namespaces[0];
        if (auto found = found_on_paths(state, *from, name, missed)) return {.found = std::move(found), .space = from};
    }
    for (const auto &link : from->links) {
        if (!link.accessible(name)) continue;
        if (auto found = found_on_paths(state, *link.to, name, missed)) {
            return {.found = std::move(found), .space = link.to};
        }
    }
    return {};
}

/// Puts `library` into `space`'s list, unless it is there: as linker64's add_soinfo.
void add_to(Namespace &space, Library &library) {
    if (std::ranges::find(space.libraries, &library) == space.libraries.end()) space.libraries.push_back(&library);
}

/// Puts an instance of another namespace into `space`'s list, where linker64 would load the file again: one file
/// has one instance here (ADR-0040 decision 6). The log says so once for each namespace that takes it.
void take(Namespace &space, Library &library) {
    if (std::ranges::find(space.libraries, &library) != space.libraries.end()) return;
    if (library.ns != nullptr && library.ns != &space) {
        log_line('I', std::format("namespace \"{}\" takes library \"{}\" from namespace \"{}\", where linker64 would "
                                  "load the file again (ADR-0040 decision 6)",
                                  shown_name(space), library.object.shown_name(), shown_name(*library.ns)));
    }
    space.libraries.push_back(&library);
}

/// The namespace of a caller in `caller`, else the anonymous one, as linker64's get_caller_namespace.
Namespace &caller_namespace(State &state, const Library *caller) {
    if (caller != nullptr && caller->ns != nullptr) return *caller->ns;
    return state.anonymous != nullptr ? *state.anonymous : state.namespaces[0];
}

/// Loads the library file the search found for `name` into `space` and appends it to the list. One marked
/// DF_1_GLOBAL joins every namespace, as linker64 links such a library to all of them.
Library &load_library(State &state, std::string_view name, Found found, Namespace &space) {
    const auto image = loader::load(found.container.string());
    auto &library = state.libraries.emplace_back();
    library.object = Object{.name = std::string(base_name(name)), .image = image, .dynamic = linker::read_dynamic(image),
                            .path = std::move(found.path)};
    // The fault history tells a path an app opens for the library from this name (crash_report.h name_module).
    crash::name_module(image.bias, library.object.shown_name());
    library.container = std::move(found.container);
    library.ns = &space;
    add_to(space, library);
    if (library.object.dynamic.global) {
        for (auto &each : state.namespaces) add_to(each, library);
    }
    return library;
}

/// Loads every library `root` needs that is not loaded yet, breadth first, as linker64 does, and
/// connects each library to the ones it needs. Returns the new libraries, `root` first. `missed`
/// records a search that did not find a file somewhere.
std::vector<Library *> load_needed(State &state, Library &root, bool program, bool &missed) {
    std::vector<Library *> added{&root};
    for (std::size_t next = 0; next < added.size(); ++next) {
        Library &library = *added[next];
        for (const auto &name : library.object.dynamic.needed) {
            // In the namespace of the library that needs it, as linker64 looks for and loads it.
            auto located = locate(state, *library.ns, name, &library, true, missed);
            Library *dependency = located.loaded;
            if (dependency == nullptr) {
                if (!located.refused.empty()) throw LoadError(located.refused);
                if (!located.found) {
                    if (program && &library == &root) {
                        throw LoadError(std::format("library \"{}\" not found: needed by main executable", name));
                    }
                    throw LoadError(std::format("library \"{}\" not found: needed by {} in namespace {}", name,
                                                library.object.shown_name(), shown_name(*library.ns)));
                }
                dependency = loaded_from(state, located.found->container);
                if (dependency == nullptr) {
                    dependency = &load_library(state, name, std::move(*located.found), *located.space);
                    added.push_back(dependency);
                } else {
                    take(*located.space, *dependency);
                }
            }
            library.needed.push_back(dependency);
        }
    }
    return added;
}

/// LD_LIBRARY_PATH from the program's environment as linker64 keeps it (parse_LD_LIBRARY_PATH):
/// the directories that exist, in normal form. A directory exists when it holds libraries or the
/// guest's file system has it.
std::vector<std::string> library_path(const State &state, const char *const envp[]) {
    std::vector<std::string> directories;
    constexpr std::string_view variable = "LD_LIBRARY_PATH=";
    for (; envp != nullptr && *envp != nullptr; ++envp) {
        std::string_view value(*envp);
        if (!value.starts_with(variable)) continue;
        value.remove_prefix(variable.size());
        while (!value.empty()) {
            const auto colon = value.find(':');
            const auto part = value.substr(0, colon);
            value = colon == std::string_view::npos ? std::string_view{} : value.substr(colon + 1);
            if (part.empty()) continue;
            auto directory = vfs::absolute(part, vfs::working_directory());
            bool exists = false;
            for (const auto &entry : state.directories) exists = exists || entry.guest == directory;
            struct stat status;
            if (const auto host = vfs::host_path(directory); host && ::stat(host->c_str(), &status) == 0) {
                exists = exists || S_ISDIR(status.st_mode);
            }
            if (exists) directories.push_back(std::move(directory));
        }
    }
    return directories;
}

/// `root` and the libraries it needs, breadth first: its local group.
std::vector<Library *> local_group(Library &root) {
    std::vector<Library *> group{&root};
    std::set<Library *> seen{&root};
    for (std::size_t next = 0; next < group.size(); ++next) {
        for (auto *dependency : group[next]->needed) {
            if (seen.insert(dependency).second) group.push_back(dependency);
        }
    }
    return group;
}

/// Where the relocations of libraries loaded with `root` look for symbols, as linker64's soinfo_do_lookup
/// does: the global group, which is only the program and libraries marked DF_1_GLOBAL, as linked with -z
/// global (android_namespace_t::get_global_group, ADR-0040 decision 1), then root's local group. Not every
/// RTLD_GLOBAL library is in it: a library opened with dlopen finds its own definitions before libc.so's.
std::vector<const Object *> lookup_scope(State &state, Library &root, const std::vector<Library *> &added) {
    std::vector<const Object *> scope;
    std::set<const Object *> seen;
    const std::set<Library *> new_ones(added.begin(), added.end());
    for (auto &library : state.libraries) {
        const bool in_global_group = &library == &state.libraries.front() || library.object.dynamic.global;
        if (in_global_group && (library.linked || new_ones.contains(&library)) &&
            seen.insert(&library.object).second) {
            scope.push_back(&library.object);
        }
    }
    for (auto *library : local_group(root)) {
        if (seen.insert(&library->object).second) scope.push_back(&library->object);
    }
    return scope;
}

/// Writes the entry dl_iterate_phdr will list for `library`; listed once `list` counts it.
apkrt_object &entry_for(State &state, Library &library, std::size_t index) {
    if (index >= max_objects) throw LoadError("too many libraries");
    const auto &image = library.object.image;
    auto &entry = state.entries[index];
    entry = apkrt_object{
        .bias = image.bias,
        .phdr = reinterpret_cast<const void *>(image.bias + image.info->phdr),
        .phnum = image.info->phnum,
        .name = library.object.shown_name().c_str(),
        .tls_module_id = 0,
        .tls_offset = 0,
    };
    return entry;
}

/// What linker64 does for a debugger with each object it loads: points the object's DT_DEBUG at _r_debug when its
/// dynamic table is writable (soinfo::prelink_image), and appends the object's link_map, entry `index`'s, to the list
/// (insert_link_map_into_debug_map) between RT_ADD and RT_CONSISTENT. A reader walks the list without a lock: the
/// node is complete before the link to it is stored.
void add_to_debug_list(State &state, std::size_t index, const Object &object) {
    if (state.debug == nullptr) return;
    const auto &image = object.image;
    const auto &dynamic = object.dynamic;
    if (dynamic.debug != 0 && loader::writable_part(image).contains(dynamic.debug, sizeof(std::uint64_t))) {
        *reinterpret_cast<std::uint64_t *>(image.bias + dynamic.debug) = reinterpret_cast<std::uint64_t>(state.debug);
    }
    auto &map = state.links[index];
    map = GuestLinkMap{
        .l_addr = state.entries[index].bias,
        .l_name = image.bias == state.interpreter_base ? linker_path : state.entries[index].name,
        .l_ld = dynamic.address == 0 ? nullptr : reinterpret_cast<const void *>(image.bias + dynamic.address),
        .l_next = nullptr,
        .l_prev = state.debug_tail,
    };
    __atomic_store_n(&state.debug->r_state, rt_add, __ATOMIC_RELAXED);
    if (state.debug_tail == nullptr) {
        __atomic_store_n(&state.debug->r_map, &map, __ATOMIC_RELEASE);
    } else {
        __atomic_store_n(&state.debug_tail->l_next, &map, __ATOMIC_RELEASE);
    }
    state.debug_tail = &map;
    __atomic_store_n(&state.debug->r_state, rt_consistent, __ATOMIC_RELEASE);
}

/// The positions in `added` (one load's new libraries, its root first) in the order linker64 links them, and so
/// lists them for a debugger (notify_gdb_of_load in link_image), find_libraries steps 5 and 6: the root's local group,
/// then each new library that a library of another namespace needs, in the order the load met them, with its own
/// group; of a group, breadth first and not into a library its root's namespace cannot reach, only the new libraries
/// of the root's namespace. New libraries that no group reaches (Minato's preloads, the vdso) follow in load order.
/// A namespace reaches a library as android_namespace_t::is_accessible decides: it is the library's primary namespace
/// or holds it besides, or it is the primary namespace of a library that needs it.
std::vector<std::size_t> link_order(const State &state, const std::vector<Library *> &added) {
    std::map<const Library *, std::size_t> position;
    for (std::size_t at = 0; at < added.size(); ++at) position.emplace(added[at], at);
    std::map<const Library *, std::set<const Namespace *>> needed_from;  // the primary namespaces of its parents
    for (const auto &library : state.libraries) {
        for (const auto *dependency : library.needed) needed_from[dependency].insert(library.ns);
    }
    std::vector<Library *> roots;
    if (!added.empty()) roots.push_back(added.front());
    for (const auto *library : added) {
        for (auto *dependency : library->needed) {
            if (dependency->ns != library->ns && position.contains(dependency) &&
                std::ranges::find(roots, dependency) == roots.end()) {
                roots.push_back(dependency);
            }
        }
    }
    std::vector<std::size_t> order;
    std::set<const Library *> linked;
    for (auto *root : roots) {
        const Namespace *space = root->ns;
        const std::set<const Library *> held(space->libraries.begin(), space->libraries.end());
        const auto reaches = [&](const Library *library) {
            if (library->ns == space || held.contains(library)) return true;
            const auto parents = needed_from.find(library);
            return parents != needed_from.end() && parents->second.contains(space);
        };
        std::vector<const Library *> group{root};
        std::set<const Library *> seen{root};
        for (std::size_t next = 0; next < group.size(); ++next) {
            const Library *library = group[next];
            if (library->ns == space && position.contains(library) && linked.insert(library).second) {
                order.push_back(position.at(library));
            }
            for (const auto *dependency : library->needed) {
                if (seen.insert(dependency).second && reaches(dependency)) group.push_back(dependency);
            }
        }
    }
    for (std::size_t at = 0; at < added.size(); ++at) {
        if (linked.insert(added[at]).second) order.push_back(at);
    }
    return order;
}

void list(State &state, std::size_t count) {
    state.listed = count;
    if (state.loader != nullptr) __atomic_store_n(&state.loader->object_count, count, __ATOMIC_RELEASE);
}

Library *containing(State &state, std::uint64_t address) {
    for (auto &library : state.libraries) {
        if (!library.linked) continue;
        const auto &image = library.object.image;
        const auto *headers = reinterpret_cast<const std::uint32_t *>(image.bias + image.info->phdr);
        for (std::uint32_t index = 0; index < image.info->phnum; ++index) {
            const auto *header = headers + 14 * index;  // Elf64_Phdr: 56 bytes
            std::uint64_t vaddr, size;
            std::memcpy(&vaddr, header + 4, 8);
            std::memcpy(&size, header + 10, 8);
            if (header[0] == pt_load && address >= image.bias + vaddr && address < image.bias + vaddr + size) {
                return &library;
            }
        }
    }
    return nullptr;
}

bool is_handle(State &state, const void *handle) {
    for (auto &library : state.libraries) {
        if (&library == handle && library.linked) return true;
    }
    return false;
}

/// The address dlsym returns for `symbol` of `library`: for a TLS variable, this thread's copy.
void *address_of(State &state, const Library &library, const linker::Symbol &symbol) {
    const auto &object = library.object;
    if ((symbol.info & 0xf) == stt_tls) {
        if (object.static_tls) {
            return static_cast<char *>(apkrt_get_guest_tls()) + object.tls_offset + static_cast<std::int64_t>(symbol.value);
        }
        const std::uint64_t index[2] = {object.tls_module_id, symbol.value};  // TlsIndex
        return call_guest(state.tls_get_addr, index);
    }
    return reinterpret_cast<void *>(linker::symbol_address(object, symbol));
}

// --- libdl, called by guest code through ld-android.so ------------------------------------------
//
// ld-android.so takes a lock of its own before it calls in, as linker64 takes g_dl_mutex, so guest
// threads wait for each other there, in guest code, where signals reach them (ADR-0025, decision 8).
// The runtime's lock only keeps them apart from start-up work, which waits for no guest thread and
// runs guest code under the lock only on the program's thread before it starts any other (the ifunc
// resolvers of load_program, ADR-0028): a plain lock is enough here (decision 9).

/// The folders of a namespace's search path, separated by colons, as linker64 keeps them (parse_path).
std::vector<std::string> split_search_path(std::string_view value) {
    std::vector<std::string> folders;
    while (!value.empty()) {
        const auto colon = value.find(':');
        const auto part = value.substr(0, colon);
        value = colon == std::string_view::npos ? std::string_view{} : value.substr(colon + 1);
        if (!part.empty()) folders.push_back(vfs::absolute(part, vfs::working_directory()));
    }
    return folders;
}

/// Adds `parent`'s shared group to `space`, as linker64's create_namespace does for a namespace that is not
/// shared (get_shared_group): for the default namespace its global group (the program and DF_1_GLOBAL libraries),
/// for another one its RTLD_GLOBAL libraries.
void add_shared_group(State &state, Namespace &space, const Namespace &parent) {
    const bool is_default = &parent == &state.namespaces[0];
    for (auto *library : parent.libraries) {
        const bool global_group = library == &state.libraries.front() || library->object.dynamic.global;
        if (is_default ? global_group : library->global) add_to(space, *library);
    }
}

/// The namespace of a search path that an ld-android.so of ADR-0033 e0 hands over (dlopen_in): the path's folders,
/// then everything a plain dlopen finds, as e0 had it. So a shared copy of the default namespace, with its
/// libraries and its links to com_android_art, behind those folders.
Namespace &search_path_namespace(State &state, std::string_view search_path) {
    auto folders = split_search_path(search_path);
    const std::string name = "(search path " + std::string(search_path) + ")";
    for (auto &space : state.namespaces) {
        if (space.name == name) return space;
    }
    const Namespace &system = state.namespaces[0];
    auto &space = state.namespaces.emplace_back(Namespace{.name = name, .ld_library_paths = std::move(folders)});
    space.ld_library_paths.insert(space.ld_library_paths.end(), system.ld_library_paths.begin(),
                                  system.ld_library_paths.end());
    space.default_library_paths = system.default_library_paths;
    space.links = system.links;
    for (auto *library : system.libraries) add_to(space, *library);
    return space;
}

/// The namespace `handle` stands for, or null when it is none of the loader's.
Namespace *as_namespace(State &state, const void *handle) {
    for (auto &space : state.namespaces) {
        if (&space == handle) return &space;
    }
    return nullptr;
}

/// Entry hooks (ADR-0072 decision 3 b): a container whose converter redirected the first instruction of a function
/// (libffi's closure functions, called by direct branch inside their library) has a slot per hook, which the loader
/// set to the hook's original stub. Where an override of the function's name applies to this object
/// (linker::override_for, the same rule as for a relocation), the slot becomes the override's replacement.
/// override_for itself gives the override the original stub as its `original`, here and wherever else it resolves the
/// name (dlsym, a later import).
void apply_entry_hooks(const Library &library) {
    const auto &image = library.object.image;
    const auto *info = image.info;
    if (info == nullptr || info->version < APK_CONTAINER_ENTRY_HOOKS_VERSION || info->entry_hook_count == 0) return;
    const auto base = reinterpret_cast<std::uint64_t>(image.header);
    auto *slots = reinterpret_cast<apk_runtime_slots *>(base + info->runtime_slots);
    const auto *hooks = reinterpret_cast<const apk_entry_hook *>(base + info->entry_hooks);
    for (std::uint32_t index = 0; index < info->entry_hook_count && index < APK_MAX_ENTRY_HOOKS; ++index) {
        const std::string_view name(hooks[index].name, ::strnlen(hooks[index].name, sizeof hooks[index].name));
        const auto *found = linker::find_symbol(library.object, name);
        if (found == nullptr) continue;
        const auto *taken = linker::override_for(name, library.object, *found);  // also sets the original stub
        if (taken == nullptr) continue;
        slots->hook[index] = linker::symbol_address(*taken->wrapper, *taken->replacement);
    }
}

/// ART's heap window (ADR-0033 decision 3): when the library that defines gHeapWindowBase and gHeapWindowSize
/// (libartbase) loads, their addresses go to the fault-site line, which tells an ART reference used as an address (on
/// Android the two are the same number) by its base-is class with no lock (crash::note_heap_window).
void note_heap_window(std::span<const Object *const> objects) {
    for (const auto *object : objects) {
        const auto *base = linker::find_symbol(*object, "_ZN3art15gHeapWindowBaseE");
        const auto *size = linker::find_symbol(*object, "_ZN3art15gHeapWindowSizeE");
        if (base == nullptr || size == nullptr || base->section == 0 || size->section == 0) continue;
        crash::note_heap_window(reinterpret_cast<const std::uint64_t *>(linker::symbol_address(*object, *base)),
                                reinterpret_cast<const std::uint64_t *>(linker::symbol_address(*object, *size)));
        return;
    }
}

/// Before the constructors of `objects` run: a library that defines JSGlobalContextCreate is JavaScriptCore, which
/// reads its options, the JIT's among them, from the environment (in a static initializer of some builds, else at the
/// first context), and mprotects its code pool executable, which iOS refuses (the guest's answer is EACCES, and JSC
/// crashes on it). So the two variables are set first, whatever the app set itself.
void prepare_jit_engines(State &state, std::span<const Object *const> objects) {
    if (state.jsc_set_environment == nullptr) return;
    for (const auto *object : objects) {
        if (linker::find_symbol(*object, "JSGlobalContextCreate") != nullptr) {
            call_guest(state.jsc_set_environment);
            return;
        }
    }
}

/// dlopen, or android_dlopen_ext in the namespace `in`, or in the one of an e0 ld-android.so's `search_path`.
void *guest_dlopen(const char *name, int flags, const void *caller, int *error_number,
                   const char *search_path = nullptr, Namespace *in = nullptr) {
    auto &state = ::apkrt::dl::state();
    const std::lock_guard lock(state.mutex);
    if (name == nullptr) return &state.libraries.front();
    const std::string wanted(name);
    // linker64 searches with open(): one that failed leaves ENOENT in errno, whatever came after.
    struct ReportMissed {
        bool missed = false;
        int *error_number;
        ~ReportMissed() {
            if (missed && error_number != nullptr) *error_number = linux_enoent;
        }
    } report{.error_number = error_number};

    // The namespace it opens in: the one android_dlopen_ext names, else the caller's, as linker64 takes the
    // caller's (get_caller_namespace); a caller outside every library gets the anonymous one.
    const Library *calling = containing(state, reinterpret_cast<std::uint64_t>(caller));
    Namespace &space = in != nullptr            ? *in
                       : search_path != nullptr ? search_path_namespace(state, search_path)
                                                : caller_namespace(state, calling);
    // Even RTLD_NOLOAD looks for the file: a library is loaded under another name or not at all.
    auto located = locate(state, space, wanted, calling, false, report.missed);
    Library *loaded = located.loaded;
    if (loaded == nullptr) {
        if (!located.found) {
            set_error(located.refused.empty() ? std::format("dlopen failed: library \"{}\" not found", wanted)
                                              : "dlopen failed: " + located.refused);
            return nullptr;
        }
        loaded = loaded_from(state, located.found->container);
        if (loaded != nullptr) take(*located.space, *loaded);
    }
    if (loaded != nullptr && loaded->linked) {
        if (flags & rtld_global) loaded->global = true;
        return loaded;
    }
    if (flags & rtld_noload) {
        set_error(std::format("dlopen failed: library \"{}\" wasn't loaded and RTLD_NOLOAD prevented it", wanted));
        return nullptr;
    }
    const auto before = state.libraries.size();
    try {
        Library *root = &load_library(state, wanted, std::move(*located.found), *located.space);
        auto added = load_needed(state, *root, false, report.missed);
        const auto scope = lookup_scope(state, *root, added);
        for (auto *library : added) linker::relocate(library->object, scope);
        for (auto *library : added) apply_entry_hooks(*library);

        // Dynamic TLS for the new ones that have a TLS segment (register_soinfo_tls).
        auto index = state.listed;
        const auto first = index;
        for (auto *library : added) {
            auto &entry = entry_for(state, *library, index++);
            library->object.static_tls = false;
            if (state.register_tls != nullptr) {
                library->object.tls_module_id = call_guest(state.register_tls, &entry, &library->object.tls_generation);
            }
        }
        for (auto *library : added) linker::relocate_tls(library->object, scope, state.tls_resolvers);

        for (auto *library : added) {
            library->linked = true;
            library->group_root = root;
            // linker64 gives all of them the flags, and DF_1_GLOBAL implies RTLD_GLOBAL (soinfo::set_dt_flags_1).
            library->global = (flags & rtld_global) != 0 || library->object.dynamic.global;
            // The local group root's target SDK version, which soinfo::get_target_sdk_version gives each of them.
            library->target_sdk = target_sdk_version(state);
        }
        for (const auto at : link_order(state, added)) add_to_debug_list(state, first + at, added[at]->object);
        list(state, index);
        std::vector<const Object *> objects;
        for (auto *library : added) objects.push_back(&library->object);
        prepare_jit_engines(state, objects);
        note_heap_window(objects);
        // GNU_RELRO read-only once relocated, before the constructors, as linker64's soinfo::protect_relro.
        for (const auto *object : objects) linker::protect_relro(*object);
        linker::run_constructors(objects, state.argc, state.argv, state.envp, false);
        return root;
    } catch (const std::exception &failure) {
        set_error(std::format("dlopen failed: {}", failure.what()));
        // What dyld loaded stays mapped (ADR-0003); the guest never sees it, nor does any namespace.
        std::set<const Library *> dropped;
        for (auto index = before; index < state.libraries.size(); ++index) dropped.insert(&state.libraries[index]);
        for (auto &each : state.namespaces) {
            std::erase_if(each.libraries, [&](const Library *library) { return dropped.contains(library); });
        }
        while (state.libraries.size() > before) state.libraries.pop_back();
        return nullptr;
    }
}

// android_create_namespace's types (linker.h at the tag).
constexpr std::uint64_t namespace_isolated = 1;
constexpr std::uint64_t namespace_shared = 2;
constexpr std::uint64_t namespace_exempt_list = 0x08000000;
constexpr std::uint64_t namespace_also_used_as_anonymous = 0x10000000;

/// android_create_namespace, as linker64's create_namespace does (ADR-0040 decision 4): the parent is the given
/// one, else the caller's namespace; a shared namespace takes the parent's folders, permitted paths, libraries and
/// links, another one the parent's shared group. One that asks to be the anonymous namespace becomes it, unless one
/// is already (set_anonymous_namespace).
void *guest_create_namespace(const char *name, const char *ld_library_path, const char *default_library_path,
                             std::uint64_t type, const char *permitted_path, void *parent_handle, const void *caller) {
    auto &state = ::apkrt::dl::state();
    const std::lock_guard lock(state.mutex);
    Namespace *parent = parent_handle != nullptr ? as_namespace(state, parent_handle) : nullptr;
    if (parent_handle != nullptr && parent == nullptr) {
        set_error("android_create_namespace failed: invalid parent namespace");
        return nullptr;
    }
    if (parent == nullptr) {
        parent = &caller_namespace(state, containing(state, reinterpret_cast<std::uint64_t>(caller)));
    }
    auto &space = state.namespaces.emplace_back(Namespace{
        .name = name != nullptr ? name : "", .isolated = (type & namespace_isolated) != 0,
        .exempt_list = (type & namespace_exempt_list) != 0,
        .ld_library_paths = split_search_path(ld_library_path != nullptr ? ld_library_path : ""),
        .default_library_paths = split_search_path(default_library_path != nullptr ? default_library_path : ""),
        .permitted_paths = split_search_path(permitted_path != nullptr ? permitted_path : "")});
    if ((type & namespace_shared) != 0) {
        space.ld_library_paths.insert(space.ld_library_paths.end(), parent->ld_library_paths.begin(),
                                      parent->ld_library_paths.end());
        space.default_library_paths.insert(space.default_library_paths.end(), parent->default_library_paths.begin(),
                                           parent->default_library_paths.end());
        space.permitted_paths.insert(space.permitted_paths.end(), parent->permitted_paths.begin(),
                                     parent->permitted_paths.end());
        for (auto *library : parent->libraries) add_to(space, *library);
        space.links = parent->links;
    } else {
        add_shared_group(state, space, *parent);
    }
    if ((type & namespace_also_used_as_anonymous) != 0) {
        if (state.anonymous != nullptr) {
            set_error(std::format("android_create_namespace failed: failed to set namespace: [name=\"{}\", "
                                  "ld_library_path=\"{}\", default_library_paths=\"{}\" permitted_paths=\"{}\"] as the "
                                  "anonymous namespace",
                                  space.name, joined(space.ld_library_paths), joined(space.default_library_paths),
                                  joined(space.permitted_paths)));
            state.namespaces.pop_back();
            return nullptr;
        }
        state.anonymous = &space;
    }
    return &space;
}

/// android_link_namespaces and android_link_namespaces_all_libs (`sonames` null): links `from` to `to` for the
/// sonames, separated by colons, or for all.
int guest_link_namespaces(void *from_handle, void *to_handle, const char *sonames) {
    auto &state = ::apkrt::dl::state();
    const std::lock_guard lock(state.mutex);
    Namespace *from = as_namespace(state, from_handle);
    Namespace *to = as_namespace(state, to_handle);
    if (from == nullptr || to == nullptr) {
        set_error("android_link_namespaces failed: invalid namespace");
        return -1;
    }
    NamespaceLink link{.to = to, .all = sonames == nullptr};
    if (sonames != nullptr) {
        if (*sonames == '\0') {
            set_error("android_link_namespaces failed: the list of shared libraries is empty");
            return -1;
        }
        for (std::string_view rest(sonames); !rest.empty();) {
            const auto colon = rest.find(':');
            if (const auto part = rest.substr(0, colon); !part.empty()) link.sonames.emplace(part);
            rest = colon == std::string_view::npos ? std::string_view{} : rest.substr(colon + 1);
        }
    }
    from->links.push_back(std::move(link));
    return 0;
}

/// android_get_exported_namespace: "default" for the program's namespace, as for a program in /system/bin
/// (ADR-0040 decision 2), com_android_art and com_android_conscrypt for the APEXes'; no "system".
void *guest_exported_namespace(const char *name) {
    auto &state = ::apkrt::dl::state();
    const std::lock_guard lock(state.mutex);
    if (name == nullptr || state.namespaces.size() < 3) return nullptr;
    for (std::size_t index = 0; index < 3; ++index) {
        if (state.namespaces[index].name == name) return &state.namespaces[index];
    }
    return nullptr;
}

/// android_dlopen_ext with ANDROID_DLEXT_USE_NAMESPACE.
void *guest_dlopen_namespace(const char *name, int flags, const void *caller, int *error_number, void *handle) {
    Namespace *space = nullptr;
    {
        auto &state = ::apkrt::dl::state();
        const std::lock_guard lock(state.mutex);
        space = as_namespace(state, handle);
    }
    if (space == nullptr) {
        set_error("android_dlopen_ext failed: invalid namespace");
        return nullptr;
    }
    return guest_dlopen(name, flags, caller, error_number, nullptr, space);
}

void *guest_dlsym(void *handle, const char *name, const char *version_text, const void *caller) {
    auto &state = ::apkrt::dl::state();
    const std::lock_guard lock(state.mutex);
    if (name == nullptr) {
        set_error("dlsym failed: symbol name is null");
        return nullptr;
    }
    const std::string_view version = version_text != nullptr ? version_text : "";
    const auto shown = version.empty() ? std::string(name) : std::format("{}, version {}", name, version);

    const Library *found_in = nullptr;
    const linker::Symbol *symbol = nullptr;
    const auto search = [&](const Library &library) {
        if (symbol == nullptr && (symbol = linker::find_symbol(library.object, name, version)) != nullptr) {
            found_in = &library;
        }
    };
    if (handle == rtld_default || handle == rtld_next) {
        // The libraries of the caller's namespace in its order (after the caller for RTLD_NEXT), those opened with
        // RTLD_GLOBAL or by an app below target SDK 23, then the caller's local group, as dlsym_linear_lookup does.
        Library *caller_library = containing(state, reinterpret_cast<std::uint64_t>(caller));
        bool started = handle == rtld_default;
        for (auto *library : caller_namespace(state, caller_library).libraries) {
            if (!started) {
                started = library == caller_library;
                continue;
            }
            if (library->linked && (library->global || library->target_sdk < 23)) search(*library);
        }
        if (symbol == nullptr && caller_library != nullptr) {
            bool after_caller = handle == rtld_default;
            for (auto *library : local_group(*caller_library->group_root)) {
                if (after_caller) search(*library);
                after_caller = after_caller || library == caller_library;
            }
        }
    } else {
        if (!is_handle(state, handle)) {
            set_error(std::format("dlsym failed: invalid handle: {}", handle));
            return nullptr;
        }
        for (auto *library : local_group(*static_cast<Library *>(handle))) search(*library);
    }
    if (symbol == nullptr) {
        set_error(std::format("undefined symbol: {}", shown));
        return nullptr;
    }
    if (linker::watched(name)) {
        const Library *caller_library = containing(state, reinterpret_cast<std::uint64_t>(caller));
        linker::note_resolved("dlsym", name, caller_library != nullptr ? caller_library->object.name : "?",
                              found_in->object.name);
    }
    // The FPS unlock's wrappers stand for the registration functions here too (ADR-0066).
    if (const auto *known = linker::override_of(name); known != nullptr && &found_in->object != known->wrapper) {
        const Library *caller_library = containing(state, reinterpret_cast<std::uint64_t>(caller));
        if (caller_library == nullptr || &caller_library->object != known->wrapper) {
            if (const auto *taken = linker::override_for(name, found_in->object, *symbol); taken != nullptr) {
                return reinterpret_cast<void *>(linker::symbol_address(*taken->wrapper, *taken->replacement));
            }
        }
    }
    return address_of(state, *found_in, *symbol);
}

int guest_dlclose(void *handle) {
    auto &state = ::apkrt::dl::state();
    const std::lock_guard lock(state.mutex);
    if (!is_handle(state, handle)) {
        set_error(std::format("dlclose failed: invalid handle: {}", handle));
        return -1;
    }
    return 0;  // loaded code stays loaded (ADR-0003)
}

const char *guest_dlerror() {
    if (!error_pending) return nullptr;
    error_pending = false;
    return error_message;
}

/// Dl_info on Android.
struct DlInfo {
    const char *fname;
    void *fbase;
    const char *sname;
    void *saddr;
};

int guest_dladdr(const void *address, void *raw_info) {
    auto &state = ::apkrt::dl::state();
    const std::lock_guard lock(state.mutex);
    const auto target = reinterpret_cast<std::uint64_t>(address);
    const Library *library = containing(state, target);
    // An address of linker64 is in no library for dladdr: ld-android.so's soinfo, which stands for linker64 in the
    // list, has no base and no size (dlfcn.cpp get_libdl_info), so find_containing_library passes over it.
    if (library == nullptr || library->object.image.bias == state.interpreter_base) return 0;
    auto &info = *static_cast<DlInfo *>(raw_info);
    const auto &object = library->object;
    info = {object.shown_name().c_str(), reinterpret_cast<void *>(object.image.bias), nullptr, nullptr};
    if (const auto *symbol = linker::find_symbol_by_address(object, target)) {
        info.sname = linker::symbol_name(object, *symbol).data();  // NUL-terminated in the string table
        info.saddr = reinterpret_cast<void *>(object.image.bias + symbol->value);
    }
    return 1;
}

/// Ends the process the way linker64 ends a program it cannot link: the message on stderr, then in
/// the log, which is stderr here too, in logcat's tag format as our liblog.so writes it.
/// With an FPS unlock (ADR-0066), its library, loaded as linker64 loads an LD_PRELOAD library: after the program, in
/// the global group, before anything is relocated; with the rate written into it and the overrides of the two
/// registration functions pointing at its wrappers. The libraries it adds to the program's group, none without one.
std::vector<Library *> preload_frame_rate(State &state, Library &program, bool &missed) {
    if (state.frame_rate_unlock == 0) return {};
    constexpr std::string_view name = "libminato-frame-rate.so";
    auto located = locate(state, *program.ns, name, &program, true, missed);
    if (located.loaded != nullptr) return {};  // a library the program needs: it is already in the group
    if (!located.found) throw LoadError(std::format("library \"{}\" not found: needed for the FPS unlock", name));
    auto &library = load_library(state, name, std::move(*located.found), *located.space);
    library.object.dynamic.global = true;  // in the global group, where linker64 puts its LD_PRELOAD libraries
    auto added = load_needed(state, library, false, missed);
    const auto &object = library.object;
    const auto symbol = [&](const char *wanted) {
        const auto *found = linker::find_symbol(object, wanted);
        if (found == nullptr) throw LoadError(std::format("{} lacks {}", name, wanted));
        return found;
    };
    *reinterpret_cast<std::int32_t *>(linker::symbol_address(object, *symbol("minato_frame_rate_target"))) =
        state.frame_rate_unlock;
    std::vector<linker::Override> overrides;
    const char *const runtimes[] = {"il2cpp", "mono"};
    for (std::size_t index = 0; index < std::size(runtimes); ++index) {
        const auto *original = symbol(std::format("minato_frame_rate_{}_original", runtimes[index]).c_str());
        auto *slot = reinterpret_cast<std::uint64_t *>(linker::symbol_address(object, *original));
        overrides.push_back({.name = std::format("{}_add_internal_call", runtimes[index]),
                             .wrapper = &object,
                             .replacement = symbol(std::format("minato_frame_rate_{}_add_internal_call",
                                                               runtimes[index]).c_str()),
                             .original = slot});
    }
    linker::set_overrides(std::move(overrides));
    return added;
}

/// A guest library of the system's that the loader preloads like an LD_PRELOAD library, when it is there: loaded, in
/// the global group, with the libraries it needs. None when the system lacks it (an old system: nothing is switched) or
/// the program already has it.
struct Preloaded {
    Library *library = nullptr;
    std::vector<Library *> added;
};

/// Whether the program links libc, as every normal Android process does. A libc-less program (the raw dynamic M2
/// fixtures) is not one linker64 would inject an LD_PRELOAD library into usefully: a switch library needs libc, and
/// only the program's own libc is in a library's lookup scope (lookup_scope), not one a preload pulls in, so the
/// preload's libc imports (__cxa_finalize) would not resolve and the program would not link.
bool program_links_libc(Library &program) {
    for (auto *library : local_group(program)) {
        if (library->object.name == "libc.so") return true;
    }
    return false;
}

std::optional<Preloaded> preload_optional(State &state, Library &program, bool &missed, std::string_view name) {
    if (!program_links_libc(program)) return std::nullopt;  // no libc in scope for the preload's own imports
    auto located = locate(state, *program.ns, name, &program, true, missed);
    if (located.loaded != nullptr || !located.found) return std::nullopt;
    auto &library = load_library(state, name, std::move(*located.found), *located.space);
    library.object.dynamic.global = true;
    auto added = load_needed(state, library, false, missed);
    return Preloaded{&library, std::move(added)};
}

/// The vDSO's stand-in, libminato-vdso.so (runtime/bionic/src/vdso.S), when it is among the system's libraries: loaded
/// right after the program, as linker64 adds the kernel's vDSO after the program and linker64 (add_vdso), and named
/// "[vdso]" as there. It is in the default namespace and in no group, so that neither the program's libraries nor
/// dlsym find its names, as linker64's soinfo of it is in no group. Null without it.
Library *load_vdso(State &state, Library &program, bool &missed) {
    constexpr std::string_view name = "libminato-vdso.so";
    auto located = locate(state, *program.ns, name, &program, true, missed);
    if (located.loaded != nullptr || !located.found) return nullptr;
    auto found = std::move(*located.found);
    found.path = "[vdso]";
    auto &library = load_library(state, name, std::move(found), *located.space);
    state.vdso_header = library.object.image.bias;  // ELF address 0 holds its ELF header (vdso.lds)
    return &library;
}

const linker::Symbol *required_symbol(const linker::Object &object, std::string_view library, const char *wanted) {
    const auto *found = linker::find_symbol(object, wanted);
    if (found == nullptr) throw LoadError(std::format("{} lacks {}", library, wanted));
    return found;
}

/// The LuaJIT switch, libminato-luajit.so (runtime/android/luajit.c), loaded as an LD_PRELOAD library like the FPS
/// unlock's when it is among the system's libraries, and without an error when it is not: luaL_openlibs of an object
/// that also defines luaJIT_setmode becomes its wrapper, which switches LuaJIT's trace compiler off after the libraries
/// are open, so that it never asks for executable memory. The libraries it adds to the program's group, none without
/// it.
std::vector<Library *> preload_luajit_switch(State &state, Library &program, bool &missed) {
    constexpr std::string_view name = "libminato-luajit.so";
    auto preloaded = preload_optional(state, program, missed, name);
    if (!preloaded) return {};
    const auto &object = preloaded->library->object;
    const auto symbol = [&](const char *wanted) { return required_symbol(object, name, wanted); };
    linker::add_overrides({{.name = "luaL_openlibs",
                            .wrapper = &object,
                            .replacement = symbol("minato_luajit_openlibs"),
                            .original = reinterpret_cast<std::uint64_t *>(
                                linker::symbol_address(object, *symbol("minato_luajit_original"))),
                            .requires_symbol = "luaJIT_setmode",
                            .companion = reinterpret_cast<std::uint64_t *>(
                                linker::symbol_address(object, *symbol("minato_luajit_setmode")))}});
    return std::move(preloaded->added);
}

/// The Mono switch, libminato-mono.so (runtime/android/mono.c, ADR-0071 decision 3), loaded the same way:
/// mono_jit_set_aot_mode of an object that also defines mono_jit_init_version (Mono's embedding library) becomes its
/// wrapper, which hands Mono the interpreter's mode, so that its JIT never asks for executable memory. The libraries
/// it adds to the program's group, none without it.
std::vector<Library *> preload_mono_switch(State &state, Library &program, bool &missed) {
    constexpr std::string_view name = "libminato-mono.so";
    auto preloaded = preload_optional(state, program, missed, name);
    if (!preloaded) return {};
    const auto &object = preloaded->library->object;
    const auto symbol = [&](const char *wanted) { return required_symbol(object, name, wanted); };
    linker::add_overrides({{.name = "mono_jit_set_aot_mode",
                            .wrapper = &object,
                            .replacement = symbol("minato_mono_set_aot_mode"),
                            .original = reinterpret_cast<std::uint64_t *>(
                                linker::symbol_address(object, *symbol("minato_mono_original"))),
                            .requires_symbol = "mono_jit_init_version"}});
    return std::move(preloaded->added);
}

/// libffi closures without executable memory, libminato-ffi.so (runtime/android/ffi.c, ADR-0072), loaded the same way:
/// ffi_closure_alloc, ffi_closure_free and ffi_prep_closure_loc of an object that defines the other two become its
/// pool wrappers, so that a closure's code is a trampoline of the signed library instead of memory the app made
/// executable. Where the three names are called from inside their own library by direct branches, the names are not
/// enough (the converter's entry hook, ADR-0072 decision 3 b).
std::vector<Library *> preload_ffi_closures(State &state, Library &program, bool &missed) {
    constexpr std::string_view name = "libminato-ffi.so";
    auto preloaded = preload_optional(state, program, missed, name);
    if (!preloaded) return {};
    const auto &object = preloaded->library->object;
    const auto symbol = [&](const char *wanted) { return required_symbol(object, name, wanted); };
    const auto slot = [&](const char *wanted) {
        return reinterpret_cast<std::uint64_t *>(linker::symbol_address(object, *symbol(wanted)));
    };
    linker::add_overrides({{.name = "ffi_closure_alloc",
                            .wrapper = &object,
                            .replacement = symbol("minato_ffi_closure_alloc"),
                            .original = slot("minato_ffi_alloc_original"),
                            .requires_symbol = "ffi_prep_closure_loc"},
                           {.name = "ffi_closure_free",
                            .wrapper = &object,
                            .replacement = symbol("minato_ffi_closure_free"),
                            .original = slot("minato_ffi_free_original"),
                            .requires_symbol = "ffi_prep_closure_loc"},
                           {.name = "ffi_prep_closure_loc",
                            .wrapper = &object,
                            .replacement = symbol("minato_ffi_prep_closure_loc"),
                            .original = slot("minato_ffi_prep_original"),
                            .requires_symbol = "ffi_closure_alloc"}});
    return std::move(preloaded->added);
}

/// The SDL swap override, libminato-sdl.so (runtime/android/sdl.c), loaded the same way: SDL_GL_SwapWindow of an
/// object that also defines SDL_GL_GetCurrentContext (SDL 2) becomes its wrapper, which answers 0 for a swap that
/// failed in SDL's context backup at a pause (no context current, the activity paused). The libraries it adds to
/// the program's group, none without it.
std::vector<Library *> preload_sdl_swap(State &state, Library &program, bool &missed) {
    constexpr std::string_view name = "libminato-sdl.so";
    auto preloaded = preload_optional(state, program, missed, name);
    if (!preloaded) return {};
    const auto &object = preloaded->library->object;
    const auto slot = [&](const char *wanted) {
        return reinterpret_cast<std::uint64_t *>(
            linker::symbol_address(object, *required_symbol(object, name, wanted)));
    };
    linker::add_overrides({{.name = "SDL_GL_SwapWindow",
                            .wrapper = &object,
                            .replacement = required_symbol(object, name, "minato_sdl_swap_window"),
                            .original = slot("minato_sdl_swap_original"),
                            .requires_symbol = "SDL_GL_GetCurrentContext",
                            .companion = slot("minato_sdl_current_context")}});
    // The wrapper's weak import minato_activity_paused is answered by libc.so, which reads the int whose address
    // the loader enters here: the host's paused flag (apkrt_session_post toggles it at onPause/onStop and
    // onResume). libc is in scope -- preload_optional returned non-null only because the program links libc.
    for (auto *library : local_group(program)) {
        if (library->object.name != "libc.so") continue;
        if (const auto *flag = linker::find_symbol(library->object, "minato_activity_paused_flag"); flag != nullptr) {
            *reinterpret_cast<int **>(linker::symbol_address(library->object, *flag)) =
                apkrt::session::activity_paused_address();
        }
        break;
    }
    return std::move(preloaded->added);
}

/// The JavaScriptCore switch, libminato-jsc.so (runtime/android/jsc.c), loaded the same way: its one function, which
/// sets the two variables that make JavaScriptCore start its interpreter (ADR-0071), is kept for the loader to call
/// when a library that defines JSGlobalContextCreate is mapped (prepare_jit_engines).
std::vector<Library *> preload_jsc_switch(State &state, Library &program, bool &missed) {
    constexpr std::string_view name = "libminato-jsc.so";
    auto preloaded = preload_optional(state, program, missed, name);
    if (!preloaded) return {};
    const auto &object = preloaded->library->object;
    state.jsc_set_environment = reinterpret_cast<void (*)()>(
        linker::symbol_address(object, *required_symbol(object, name, "minato_jsc_set_environment")));
    return std::move(preloaded->added);
}

[[noreturn]] void fail(const std::string &message) {
    const auto text = std::format("CANNOT LINK EXECUTABLE \"{}\": {}", state().program_name, message);
    const auto lines = std::format("{}\nF/{:<8}: {}\n", text, "linker", text);
    static_cast<void>(::write(STDERR_FILENO, lines.data(), lines.size()));
    process::end(EXIT_FAILURE);
}

}  // namespace

int name_address(const void *address, void *info) {
    // Never waits: a guest thread may hold the loader's lock while another one exits (process::exit_callers).
    const std::unique_lock busy(state().mutex, std::try_to_lock);
    if (!busy.owns_lock()) return 0;
    return guest_dladdr(address, info);  // takes the recursive lock once more
}

void set_loader_functions(apkrt_loader &loader, std::size_t size) {
    loader.dlopen = apkrt_loader_dlopen;
    loader.dlsym = apkrt_loader_dlsym;
    loader.dlclose = apkrt_loader_dlclose;
    loader.dlerror = apkrt_loader_dlerror;
    loader.dladdr = apkrt_loader_dladdr;
    // ADR-0033 e0's and e2a's, which an older ld-android.so's table ends before.
    if (size >= offsetof(apkrt_loader, dlopen_in) + sizeof loader.dlopen_in) loader.dlopen_in = apkrt_loader_dlopen_in;
    if (size >= offsetof(apkrt_loader, dlopen_namespace) + sizeof loader.dlopen_namespace) {
        loader.create_namespace = apkrt_loader_create_namespace;
        loader.link_namespaces = apkrt_loader_link_namespaces;
        loader.exported_namespace = apkrt_loader_exported_namespace;
        loader.dlopen_namespace = apkrt_loader_dlopen_namespace;
    }
}

long loader_syscall(const apkrt_syscall_frame &frame) {
    const auto *x = frame.x;
    switch (x[8]) {
        case APKRT_NR_DLOPEN:
            return reinterpret_cast<long>(guest_dlopen(reinterpret_cast<const char *>(x[0]), static_cast<int>(x[1]),
                                                       reinterpret_cast<const void *>(x[2]), reinterpret_cast<int *>(x[3])));
        case APKRT_NR_DLSYM:
            return reinterpret_cast<long>(guest_dlsym(reinterpret_cast<void *>(x[0]), reinterpret_cast<const char *>(x[1]),
                                                      reinterpret_cast<const char *>(x[2]), reinterpret_cast<const void *>(x[3])));
        case APKRT_NR_DLCLOSE: return guest_dlclose(reinterpret_cast<void *>(x[0]));
        case APKRT_NR_DLERROR: return reinterpret_cast<long>(guest_dlerror());
        case APKRT_NR_DLADDR:
            return guest_dladdr(reinterpret_cast<const void *>(x[0]), reinterpret_cast<void *>(x[1]));
        case APKRT_NR_DLOPEN_IN:
            return reinterpret_cast<long>(guest_dlopen(reinterpret_cast<const char *>(x[0]), static_cast<int>(x[1]),
                                                       reinterpret_cast<const void *>(x[2]), reinterpret_cast<int *>(x[3]),
                                                       reinterpret_cast<const char *>(x[4])));
        case APKRT_NR_CREATE_NAMESPACE:
            return reinterpret_cast<long>(guest_create_namespace(
                reinterpret_cast<const char *>(x[0]), reinterpret_cast<const char *>(x[1]),
                reinterpret_cast<const char *>(x[2]), x[3], reinterpret_cast<const char *>(x[4]),
                reinterpret_cast<void *>(x[5]), reinterpret_cast<const void *>(x[6])));
        case APKRT_NR_LINK_NAMESPACES:
            return guest_link_namespaces(reinterpret_cast<void *>(x[0]), reinterpret_cast<void *>(x[1]),
                                         reinterpret_cast<const char *>(x[2]));
        case APKRT_NR_EXPORTED_NAMESPACE:
            return reinterpret_cast<long>(guest_exported_namespace(reinterpret_cast<const char *>(x[0])));
        case APKRT_NR_DLOPEN_NAMESPACE:
            return reinterpret_cast<long>(guest_dlopen_namespace(
                reinterpret_cast<const char *>(x[0]), static_cast<int>(x[1]), reinterpret_cast<const void *>(x[2]),
                reinterpret_cast<int *>(x[3]), reinterpret_cast<void *>(x[4])));
        default: return -38;  // ENOSYS: not one of the stubs' numbers
    }
}

std::recursive_mutex &lock() {
    return state().mutex;
}

std::string apex_libraries_config() {
    // linkerconfig gives an APEX the libraries of public.libraries.txt it provides; com_android_art provides those
    // the default namespace links to it.
    std::set<std::string, std::less<>> public_libraries;
    if (const auto host = vfs::host_path("/system/etc/public.libraries.txt")) {
        if (FILE *file = std::fopen(host->c_str(), "r")) {
            char line[256];
            while (std::fgets(line, sizeof line, file) != nullptr) {
                const std::string_view text(line);
                const auto name = text.substr(0, text.find_first_of(" \t\r\n#"));
                if (!name.empty()) public_libraries.emplace(name);
            }
            std::fclose(file);
        }
    }
    std::string art_public;
    for (const auto name : linked_to_art) {
        if (!public_libraries.contains(name)) continue;
        if (!art_public.empty()) art_public += ':';
        art_public += name;
    }
    // One line for each, by the namespace's name, as linkerconfig sorts them; libnativeloader keeps the last line
    // of a namespace and tag.
    std::string text;
    if (!art_public.empty()) text += std::format("public com_android_art {}\n", art_public);
    for (const auto &[space, libraries] : apex_jni_libraries) text += std::format("jni {} {}\n", space, libraries);
    return text;
}

std::string make_library_files_folder(const std::string &parent) {
    constexpr std::string_view prefix = "minato-libs-";
    try {
        const auto swept = sys_cpu::sweep_gone(parent, prefix);
        {
            // For the program's start, which names it in a real session, so a device run's log shows whether kill
            // tells a gone process there (log_library_folders_sweep).
            auto &record = sweep_record();
            const std::lock_guard lock(record.mutex);
            record.swept = true;
            record.counts = swept;
        }
        const auto root = std::filesystem::path(parent) / std::format("{}{}", prefix, ::getpid());
        std::error_code error;
        std::filesystem::remove_all(root, error);  // a folder an earlier process of this id left
        if (!std::filesystem::create_directories(root, error) || error) return {};
        return root.string();
    } catch (const std::exception &) {
        return {};  // an allocation or a format failure: no folder
    }
}

void log_library_folders_sweep() noexcept {
    if (::getenv("MINATO_LOADER_LOG") == nullptr) return;
    auto &record = sweep_record();
    const std::lock_guard lock(record.mutex);
    if (!record.swept || record.logged) return;
    record.logged = true;
    char line[96];
    const int length = std::snprintf(line, sizeof line, "I/apkrt   : lib folders swept %d kept %d\n",
                                     record.counts.removed, record.counts.kept);
    if (length > 0) {
        const auto count = std::min(static_cast<std::size_t>(length), sizeof line - 1);
        static_cast<void>(::write(STDERR_FILENO, line, count));
    }
}

void add_library_directory(std::string_view guest_directory, const std::filesystem::path &host_directory) {
    auto &state = ::apkrt::dl::state();
    const std::lock_guard lock(state.mutex);
    // Where the guest's links lead, as a mount's path: the search meets the folder by that name (vfs::absolute).
    add_directory(state, {vfs::absolute(guest_directory, "/"), host_directory});
}

void load_program(const std::filesystem::path &container, const loader::Image &image, const char *const argv[],
                  const char *const envp[]) {
    auto &state = ::apkrt::dl::state();
    const std::lock_guard lock(state.mutex);
    state.program_name = argv != nullptr && argv[0] != nullptr ? argv[0] : "";
    // On the program's thread (ADR-0028), with nobody to return to: whatever keeps the program from
    // linking ends it, the reading of its own dynamic section and of bionic's symbols included.
    try {
        const auto path = vfs::absolute(state.program_name, vfs::working_directory());
        // The containers next to the program's are the library files in its directory.
        const auto slash = path.rfind('/');
        add_directory(state, {slash == 0 ? std::string("/") : path.substr(0, slash), container.parent_path()});
        // The sweep's line, now that the first library folder has swept and a real session has set its log.
        log_library_folders_sweep();
        state.library_path = library_path(state, envp);
        linker::watch_resolves(envp);
        make_namespaces(state, path);

        auto &program = state.libraries.emplace_back();
        program.object = Object{.name = container.stem().string(), .image = image,
                                .dynamic = linker::read_dynamic(image), .path = path};
        crash::name_module(image.bias, program.object.shown_name());
        program.container = container;
        // In its namespace, and in every other one, as linker64 adds somain to all of them.
        program.ns = &namespace_of_program(state, path);
        for (auto &space : state.namespaces) add_to(space, program);
        bool missed = false;  // libc.so's start sets errno to 0 anyway
        auto *vdso = load_vdso(state, program, missed);
        auto added = load_needed(state, program, true, missed);
        if (vdso != nullptr) added.insert(added.begin() + 1, vdso);  // after the program, as state.libraries has it
        for (auto *library : preload_frame_rate(state, program, missed)) added.push_back(library);
        for (auto *library : preload_luajit_switch(state, program, missed)) added.push_back(library);
        for (auto *library : preload_mono_switch(state, program, missed)) added.push_back(library);
        for (auto *library : preload_sdl_swap(state, program, missed)) added.push_back(library);
        for (auto *library : preload_jsc_switch(state, program, missed)) added.push_back(library);
        for (auto *library : preload_ffi_closures(state, program, missed)) added.push_back(library);
        for (auto *library : added) {
            library->global = library != vdso;
            library->group_root = &program;
        }
        const auto scope = lookup_scope(state, program, added);
        for (auto *library : added) linker::relocate(library->object, scope);
        for (auto *library : added) apply_entry_hooks(*library);
        for (std::size_t index = 0; index < added.size(); ++index) entry_for(state, *added[index], index);
        state.listed = added.size();

        // bionic's parts: libc.so's start function, TLS resolvers and registration, and the table in
        // ld-android.so through which libdl reaches this file.
        for (auto *library : added) {
            const auto &object = library->object;
            const auto at = [&](const linker::Symbol *symbol) { return object.image.bias + symbol->value; };
            if (const auto *symbol = linker::find_symbol(object, APKRT_START_MAIN_THREAD, "APKRT_PRIVATE")) {
                state.start_main_thread = reinterpret_cast<apkrt_start_main_thread_function>(at(symbol));
            }
            if (const auto *symbol = linker::find_symbol(object, APKRT_REGISTER_TLS_MODULE, "APKRT_PRIVATE")) {
                state.register_tls = reinterpret_cast<apkrt_register_tls_module_function>(at(symbol));
            }
            if (const auto *symbol = linker::find_symbol(object, APKRT_SIGRETURN, "APKRT_PRIVATE")) {
                signals::set_default_restorer(at(symbol));
            }
            if (const auto *symbol = linker::find_symbol(object, "__tls_get_addr", "LIBC_R")) {
                state.tls_get_addr = reinterpret_cast<void *(*)(const std::uint64_t *)>(at(symbol));
            }
            if (const auto *symbol = linker::find_symbol(object, APKRT_TLSDESC_RESOLVERS, "APKRT_PRIVATE")) {
                const auto *resolvers = reinterpret_cast<const std::uint64_t *>(at(symbol));
                state.tls_resolvers = {.static_resolver = resolvers[APKRT_TLSDESC_STATIC],
                                       .dynamic_resolver = resolvers[APKRT_TLSDESC_DYNAMIC],
                                       .unresolved_weak_resolver = resolvers[APKRT_TLSDESC_UNRESOLVED_WEAK]};
            }
            if (const auto *symbol = linker::find_symbol(object, APKRT_LOADER)) {
                auto &loader = *reinterpret_cast<apkrt_loader *>(at(symbol));
                loader.objects = state.entries;
                set_loader_functions(loader, symbol->size);
                state.loader = &loader;
                state.interpreter_base = object.image.bias;  // ld-android.so stands for linker64 (AT_BASE)
                if (symbol->size >= offsetof(apkrt_loader, walk_state) + sizeof loader.walk_state) {
                    crash::note_loader(&loader);
                }
                if (symbol->size >= offsetof(apkrt_loader, debug) + sizeof loader.debug) {
                    state.debug = static_cast<GuestRDebug *>(loader.debug);
                }
                if (symbol->size >= offsetof(apkrt_loader, default_library_path) + sizeof loader.default_library_path) {
                    loader.default_library_path = state.default_library_path.c_str();
                }
            }
        }
        // The debug list as linker64 starts it (linker_main): the program, linker64 and the vdso (add_vdso), then the
        // libraries in the order linker64 links them (link_order).
        std::size_t interpreter = 0;
        for (std::size_t index = 1; index < added.size(); ++index) {
            if (added[index]->object.image.bias == state.interpreter_base) interpreter = index;
        }
        const std::size_t vdso_at = vdso != nullptr ? 1 : 0;
        if (!added.empty()) add_to_debug_list(state, 0, added[0]->object);
        if (interpreter != 0) add_to_debug_list(state, interpreter, added[interpreter]->object);
        if (vdso_at != 0) add_to_debug_list(state, vdso_at, added[vdso_at]->object);
        for (const auto index : link_order(state, added)) {
            if (index == 0 || index == interpreter || index == vdso_at) continue;
            add_to_debug_list(state, index, added[index]->object);
        }
    } catch (const std::exception &failure) {
        fail(failure.what());
    }
}

apkrt_start_main_thread_function start_main_thread() {
    return state().start_main_thread;
}

std::uint64_t interpreter_base() {
    return state().interpreter_base;
}

std::uint64_t vdso_header() {
    return state().vdso_header;
}

apkrt_start guest_start(void *start_stack) {
    auto &state = ::apkrt::dl::state();
    return apkrt_start{start_stack, state.entries, state.listed};
}

std::vector<MappedObject> mapped_objects() {
    auto &state = ::apkrt::dl::state();
    const std::lock_guard lock(state.mutex);
    std::vector<MappedObject> objects;
    for (const auto &library : state.libraries) {
        const auto &image = library.object.image;
        const auto &info = *image.info;
        objects.push_back({.path = image.bias == state.interpreter_base ? std::string(linker_file)
                                                                         : library.object.shown_name(),
                           .container = library.container,
                           .bias = image.bias,
                           .image_begin = image.bias + info.min_vaddr,
                           .image_end = image.bias + info.min_vaddr + info.image_size,
                           .program_headers = info.phdr != 0 ? reinterpret_cast<const void *>(image.bias + info.phdr)
                                                             : nullptr,
                           .program_header_count = info.phdr != 0 ? info.phnum : 0});
    }
    return objects;
}

void finish_start(int argc, char **argv, char **envp) {
    auto &state = ::apkrt::dl::state();
    std::vector<const Object *> objects;
    {
        const std::lock_guard lock(state.mutex);
        state.argc = argc;
        state.argv = argv;
        state.envp = envp;
        std::size_t index = 0;
        for (auto &library : state.libraries) {
            library.object.tls_module_id = state.entries[index].tls_module_id;
            library.object.tls_offset = state.entries[index].tls_offset;
            objects.push_back(&library.object);
            ++index;
        }
        try {
            for (const auto *object : objects) linker::relocate_tls(*object, objects, state.tls_resolvers);
        } catch (const std::exception &failure) {
            fail(failure.what());
        }
        for (auto &library : state.libraries) library.linked = true;
        list(state, state.listed);
        // GNU_RELRO read-only once the TLS relocations are in too, before the constructors, as linker64 does.
        for (const auto *object : objects) linker::protect_relro(*object);
    }
    note_heap_window(objects);
    linker::run_constructors(objects, argc, argv, envp, true);
}

}  // namespace apkrt::dl

extern "C" int apkrt_set_frame_rate_unlock(int rate) {
    if (rate != 0 && rate != 60 && rate != 120) return -1;
    auto &state = apkrt::dl::state();
    const std::lock_guard lock(state.mutex);
    state.frame_rate_unlock = rate;
    return 0;
}
