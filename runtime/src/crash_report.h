// A crash names its cause (ADR-0032 decision 8): at a guest's fatal signal the runtime writes a bounded,
// async-signal-safe record (signal, si_code, addresses, and a frame-pointer backtrace) into the last-session
// status, each address as "<library>+0x<offset>". Privacy: only a library whose name is on the engine/Android
// allow list below may appear by name; any other is written as "app library N", never its name or path.
#pragma once

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>

struct apkrt_loader;

namespace apkrt::crash {

/// Whether a library's soname may appear by name in a crash record. `soname` is the library's name as the
/// loader has it (e.g. "libil2cpp.so", "ld-android.so", "linker64"); a leading "lib" and a trailing ".so"
/// are ignored. A name is kept on an exact match, a match followed by '_' '-' or '.', or a
/// bare prefix for python/icu/v8/fmod/gdx/cocos2d/mono/crashlytics. Any other name is masked ("app library N").
bool kept_soname(std::string_view soname);

/// The allow list itself (sorted, unique, basenames with no "lib" prefix and no ".so"), for its test.
std::span<const std::string_view> keep_libs_list();

/// A loaded module that holds an address, as the loader or the async-signal-safe snapshot resolves it.
struct Module {
    bool found = false;           // false: the address is in no known module
    std::uint64_t base = 0;       // the module's load base, so address - base is the offset
    std::string_view soname;      // e.g. "libil2cpp.so"; shown only when the library is on the allow list
    int app_index = 0;           // a non-allow-listed module's "app library N" number (N >= 1), never its name
};

/// Writes one backtrace frame into out[at..cap), advancing `at`: "<soname>+0x<off>" when the module is on the
/// allow list, "app library <N>+0x<off>" when it is not (privacy: never the soname), "0x<address>" when the
/// address is in no known module. Async-signal-safe: it only writes to the buffer, no allocation.
void format_frame(char *out, std::size_t cap, std::size_t &at, std::uint64_t address, const Module &module);

/// Walks up to `limit` frames of the frame-pointer chain at `fp`, writing each as "#<n> <frame>\n" (see
/// format_frame) into out[at..cap). Fault-safe: each frame record is read with vm_read_overwrite, so an
/// unreadable frame ends the walk instead of faulting; it also ends on a chain that is not strictly upward,
/// is misaligned, or jumps more than 1 MiB (a broken chain), and after `limit` frames. `resolve` maps a
/// return address to its Module and `ctx` is passed through; async-signal-safe when `resolve` is. Returns
/// how many frames it wrote.
int write_backtrace(char *out, std::size_t cap, std::size_t &at, std::uint64_t fp, int limit,
                    Module (*resolve)(std::uint64_t address, void *ctx), void *ctx);

/// A loaded object as the resolver sees it (from dl::mapped_objects at a crash): its host address range, its
/// load bias (a guest vaddr V is at host V + bias, so vaddr = host - bias), and its soname.
struct LoadedObject {
    std::uint64_t image_begin = 0;
    std::uint64_t image_end = 0;
    std::uint64_t bias = 0;
    std::string_view soname;
};

/// Resolves a host address to a Module from the loaded objects in load order: the object that holds it gives
/// the soname and base = its bias (so format_frame's offset is the guest vaddr, matching the ELF, as Android's
/// tombstones print). A non-listed object's app_index counts the non-listed objects in load order (its "app
/// library N"). found = false when no object holds the address. (Original-code addresses; a stub/island
/// address is named by its island's guest site instead -- that path uses the island table.)
Module resolve_in_objects(std::uint64_t address, std::span<const LoadedObject> objects);

/// Registers a loaded module for the async-signal-safe resolver (the signal-frames and fault-diagnostic paths): its
/// host address range, its load bias, and its soname, which it copies (bounded to 63 bytes), so the caller's view need
/// not outlive the call. The loader calls it on each module load; it appends to a fixed, lock-free registry (modules
/// are never unloaded, ADR-0003). It writes the registry, so it is not itself for a signal handler --
/// resolve_registered reads it.
void register_module(std::uint64_t image_begin, std::uint64_t image_end, std::uint64_t bias, std::string_view soname);

/// Resolves a host address over the registered modules (register_module), with the signature write_backtrace's
/// `resolve` takes (`ctx` is unused): the same result as resolve_in_objects over the live objects, but reading the
/// append-only registry with no lock and no allocation, so a signal handler may call it (the signal-frames path).
/// found = false ("0x<address>") when no module holds the address, or when the registry was already full at the load.
Module resolve_registered(std::uint64_t address, void *ctx);

/// Empties the module registry, for tests.
void reset_modules();

/// Writes ONE async-signal-safe diagnostic line for a synchronous fault the runtime is about to deliver to a guest
/// handler -- the app's own crash handler (Unity, Crashlytics, Breakpad), which may end the process itself so the
/// runtime's exit path never writes a status (ADR-0032 decision 8; gated by MINATO_FAULT_LOG in signals.cpp):
///   "E/apkrt: fault <NAME> code <C> at <frame>, addr 0x<addr>, to the app's handler\n"
/// <NAME> is the signal (SIGSEGV/SIGBUS/SIGILL/SIGFPE/SIGTRAP/SIGABRT, else "SIG<n>"), <C> the si_code (signed),
/// <addr> the faulting address (0 for a non-fault terminating signal). <frame> names `pc`'s module as format_frame
/// does, so the privacy mask holds: a non-allow-listed library is "app library N", an address in no module "0x<pc>".
/// Resolves `pc` over the lock-free module registry (register_module) only, so no allocation and no lock the faulting
/// thread may hold; one write() to `fd`. The line is in Minato's liblog form, so the exit path's output capture
/// (process_exit.cpp is_log_line) treats it as the runtime's own words, not the app's.
void write_fault_line(int fd, int signal, int code, std::uint64_t fault_address, std::uint64_t pc);

/// A converted library's role by Minato's own classification, never its name: "IL2CPP" for libil2cpp, "engine" for an
/// engine's or runtime's own library on the allow list (unity, main, mono, godot, ...), "other" for any other (the
/// app's own code, a plugin, an Android or Minato library).
const char *library_role(std::string_view soname);

/// What the signal path knows of a guest's fatal fault, for its fault-site line.
struct FaultSite {
    int signal = 0;                    // the Linux signal: 11 SIGSEGV, 7 SIGBUS
    std::uint64_t pc = 0;              // the guest's pc (an island already left), lr and far
    std::uint64_t lr = 0;
    std::uint64_t far = 0;
    std::uint64_t registers[31] = {};  // x0..x30 as the CPU had them at the fault, x18 among them
    bool instruction_read = false;     // whether the word at pc could be read
    std::uint32_t instruction = 0;
    int rewritten_words = -1;          // words on pc's page that branch into the converter's stub area; -1 unknown
    std::uint64_t guest_x18 = 0;       // the guest's x18 as the signal path resolves it (registers[18] is the CPU's)
    bool guest_x18_renamed = false;    // it came from a (c) range's rename register, not TSD slot 11
    std::uint64_t sp = 0;              // the guest's sp, the value of an sp-based access's base
    std::uint64_t virtual_size = 0;    // the address space held when the line is written (memory_watermark's va=)
    std::uint64_t largest_hole = 0;    // the largest free range in it then (vahole=)
    // What base-is classifies the base's value against: the process ID and the highest thread ID handed out
    // (threads::new_tid: the pid, then pid + 1 on), and ART's heap window (heap_window), 0 where not known.
    std::int64_t pid = 0;
    std::int64_t last_tid = 0;
    std::uint64_t heap_window_base = 0;
    std::uint64_t heap_window_size = 0;
    // The stacks sp may be on, for sp-main and sp-thread: the main stack's usable range and the guard below it
    // (main_stack), and the faulting thread's stack as bionic's pthread attr gives it, its guard_size bytes at its low
    // end included (guest_thread_stack); 0 where not known.
    std::uint64_t main_stack_low = 0;
    std::uint64_t main_stack_high = 0;
    std::uint64_t main_stack_guard = 0;
    std::uint64_t thread_stack_base = 0;
    std::uint64_t thread_stack_size = 0;
    std::uint64_t thread_stack_guard = 0;
};

/// The guest's main stack, as program.cpp maps it once at start: its usable range [low, high) and the guard of
/// `guard` bytes below low. Lock-free.
void note_main_stack(std::uint64_t low, std::uint64_t high, std::uint64_t guard);

/// The noted main stack, 0, 0 and 0 before it is noted. No lock: a signal handler may call it.
void main_stack(std::uint64_t &low, std::uint64_t &high, std::uint64_t &guard);

/// The stack of the guest thread whose thread pointer (TPIDR_EL0 as the guest set it) is `thread_pointer`, as bionic
/// keeps it: slot 1 (TLS_SLOT_THREAD_ID) points at the thread's pthread_internal_t, whose attr holds stack_base (the
/// mapping's start), stack_size and guard_size (libc/bionic/pthread_create.cpp). False, and 0s, when any of it is not
/// mapped or the attr has no stack (bionic's main thread). Reads with vm_read_overwrite: no fault, no lock.
bool guest_thread_stack(std::uint64_t thread_pointer, std::uint64_t &base, std::uint64_t &size, std::uint64_t &guard);

/// ART's heap window (ADR-0033 decision 3, base/heap_window.h): a 32-bit reference is an object's offset from
/// gHeapWindowBase, where on Android it is the object's address below 4 GiB. dl.cpp hands over the addresses of
/// gHeapWindowBase and gHeapWindowSize when the library that defines them loads (nullptr, nullptr forgets them).
void note_heap_window(const std::uint64_t *base, const std::uint64_t *size);

/// ld-android.so's loader block (guest_interface.h apkrt_loader), whose dl_iterate_phdr counts the fault-history line
/// shows; dl.cpp hands it over when ld-android.so loads (nullptr forgets it).
void note_loader(const apkrt_loader *loader);

/// The window's base and size as ART set them, 0 and 0 before that or without ART. No lock: a signal handler may call
/// it.
void heap_window(std::uint64_t &base, std::uint64_t &size);

/// The returns of ours that a guest could take for an address later (base-from on the fault-site line): values from
/// return_kept_low up to 4 GiB, which no descriptor, error code, 0 or address is. Kept in a ring of the last
/// return_ring_size with the function and the host thread; anything else costs one compare.
inline constexpr std::uint64_t return_kept_low = 0x1000;
inline constexpr std::uint64_t return_kept_high = std::uint64_t{1} << 32;
inline constexpr std::size_t return_ring_size = 4096;
/// Set in a function's number when the value is a size the syscall told in its struct (fstat's st_size), not its
/// return.
inline constexpr std::uint32_t return_st_size = 0x8000'0000u;

/// Keeps `value` as `function`'s return (a Linux syscall's number or one of the runtime's private ones) when it lies
/// in [return_kept_low, return_kept_high). Lock-free, any thread.
void record_return(std::uint32_t function, std::uint64_t value);
inline void note_return(std::uint32_t function, std::uint64_t value) {
    if (value - return_kept_low < return_kept_high - return_kept_low) record_return(function, value);
}

/// The newest kept return equal to `value`: its function, how many returns were kept after it, and whether the
/// calling thread got it; and how often the ring has wrapped (a "none" from a wrapped ring may have lost the value). No
/// lock, no allocation: a signal handler may call it.
struct ReturnOrigin {
    bool found = false;
    std::uint32_t function = 0;
    std::uint64_t age = 0;
    bool same_thread = false;
    std::uint64_t wrapped = 0;
};
ReturnOrigin find_return(std::uint64_t value);

/// Empties the ring (tests).
void reset_returns();

/// The fault-site line, ONE write() to `fd`, for a guest SIGSEGV or SIGBUS whose pc lies in a converted library:
///   "E/apkrt: fault-site SIGSEGV lib other pc +0x4df6c lr +0x4de10 far 0x1087b x18 0x0 gx18 0x7000 slot11 zero x9,x18
///    far-in x8 rewritten-words 0 form load byte register-offset base x18=0x0 index x8=0x1087b base-is null
///    base-from syscall 62 age 3 thread same (ring wrapped 0) heap-window 0x200000000 va=3072 vahole=512 regs
///    x0=0x.. ... sp=0x.. sp-main 2496/8388608\n"
/// The library is named by library_role only; pc's and lr's offsets are guest vaddrs of that library (lr in another
/// library: "lr <role> +0x<offset>", in none: "lr 0x<address>"); far and x18 as values, x18 the CPU's register, which
/// converted code does not keep the guest's x18 in; "gx18" the guest's x18 as the signal path resolves it, with where
/// it came from: "slot11" (TSD slot 11) or "rename" (a (c)-renamed function's register); "zero" and "far-in" list the
/// registers among x0..x30 that hold 0 and the far (register numbers only, "-" for none); "rewritten-words" counts the
/// words of pc's page that the converter rewrote into a branch to its stubs (x18 islands, svc veneers, entry hooks);
/// "form" decodes the faulting load or store: kind, size, addressing mode, the base register with its value ("base
/// x20=0x10000", sp's for "sp"), the offset the address adds ("imm 0x878", "imm -0x8"; none for a post-index or a
/// register offset), and a register offset's index with its value and, unless it is a plain 64-bit index, its extend
/// and shift ("index x9=0xfffffffe sxtw 3"); "form none" for another word, "form unreadable" when pc's word could not
/// be read. Values only, so base + imm (+ index) against far tells a NULL object reached through an offset from an
/// address that was never biased. "base-is" classifies the base's value against the small numbers Minato hands a guest
/// where Android hands an address: "heap-ref" (below the heap window's size and aligned to 8: an ART reference, which
/// on Android is the object's address; "heap-window" gives the base, "-" without ART), "pid", "tid" (pid + 1 up to the
/// last tid handed out), "fd" (an open descriptor), "jni-global" and "jni-weak" (below 4 GiB with ART's kind bits 2 or
/// 3), "jni-local" (an address with kind bit 1); every class that matches, "none" for none, "null" for 0, "-" without a
/// base. "base-from" names the function of ours whose return the base's value is (find_return): "syscall <number>" (and
/// "st_size" for a size it told in its struct), "age <returns kept since>", "thread same|other"; "none" when no kept
/// return equals it; then "(ring wrapped <n>)"; "-" without a base. "va=" and "vahole=": the address space held and the
/// largest range still free in it when the line was written, in MiB as on the mem line (0 when not sampled). "regs":
/// x0..x30 and sp, values only. The stack sp is on closes the line: "sp-main <bytes>/<size>" on the main stack,
/// "sp-thread <bytes>/<size>" on the thread's bionic stack, <bytes> from the stack's guard up to sp (negative: sp in
/// the guard) of the <size> above the guard, "sp-stack none" on neither. x18 = 0 as the base with gx18 not 0 is a
/// missed x18 site (the load used the CPU's register where the guest's held a value); gx18 0 too is a guest's own x18
/// of 0; a rewritten word on the page of a load that read a wrong value points at data in .text that the converter took
/// for code. pc's module comes from the lock-free registry (resolve_registered); no allocation, no lock:
/// async-signal-safe. Nothing is written for a pc in no registered module.
void write_fault_site_line(int fd, const FaultSite &site);

// --- The fault-history line (what led up to a guest's fatal fault) ---------------------------------------------------

/// Where a syscall's path or descriptor leads, by Minato's own classes, never by name: a file under /proc (its entry
/// kept, masked), /sys or /dev; the file of a loaded library (a path whose last component is a registered module's
/// name, the module kept); an APK (a name ending in ".apk"); the app's code folder (/data/app); its data (/data/data,
/// /data/user, /data/user_de, /storage, /sdcard); another absolute path; a relative one.
enum class FileClass : std::uint8_t { none, proc, sys, dev, lib, apk, code, data, other, relative };

/// The form of a path that names a loaded library, as Android's forms go: its bare name ("libfoo.so"), a system
/// library folder's (/system/lib64, /system_ext, /vendor, /product, /odm), an APEX's (/apex/...), an app's extracted
/// libraries below /data/app (".../lib/arm64/libfoo.so"), one inside an APK (".../base.apk!/lib/arm64-v8a/libfoo.so",
/// a library the app keeps uncompressed), or another.
enum class LibraryForm : std::uint8_t { none, bare, system, apex, app, apk, other };

/// `path`'s form (LibraryForm::none for an empty one).
LibraryForm library_form(std::string_view path);

/// Notes the name the guest sees for the registered module whose bias is `bias` (dl.cpp: the name dl_iterate_phdr,
/// dladdr and /proc/self/maps give, linker64's realpath), so that classify_path tells whether a path an app uses for
/// the library is that very name. Keeps its hash and form only, never the text. The last call for a module stands.
/// Lock-free; one writer, the loader under its lock.
void name_module(std::uint64_t bias, std::string_view shown);

/// A path of Android's own that an app's calls may name (known_paths): `path` exactly or, with `prefix`, it and
/// anything below it. A "*" component stands for any one component (a package's folder), so that no app's name is
/// part of the list.
struct KnownPath {
    std::string_view path;
    bool prefix = false;
};

/// The fixed list of Android paths a call's path is matched against: /dev nodes, the property areas by their AOSP
/// context, /sys's CPU files, system and APEX folders, an app's data and code folders by their form. A history shows
/// a match as its index + 1, never the text. Append only: a number keeps its path.
std::span<const KnownPath> known_paths();

/// A path's class, with the registered module's index + 1 for `lib` and, for `proc`, the path below "/proc/" masked:
/// lowercase letters, '_', '.', '-' and '/' as they are, a run of digits as "N", any other byte as '?', at most 18
/// bytes ("self/maps", "N/task/N/stat"). For `lib`, the path's form, the form of the name the guest sees for the
/// module (name_module; none before it is named) and whether the path is that name byte for byte. For `sys`, `dev`,
/// `code`, `data` and `other`, `known`: the index + 1 of the known_paths entry the path matches (the one with the
/// most components; of those an exact one; of those the first), 0 for none.
struct PathClass {
    FileClass file = FileClass::none;
    std::uint16_t module = 0;
    char entry[19] = {};
    LibraryForm form = LibraryForm::none;
    LibraryForm shown_form = LibraryForm::none;
    bool shown = false;
    std::uint8_t known = 0;
};

/// `path`'s class (at most its first 4096 bytes). Reads the module registry without a lock.
PathClass classify_path(std::string_view path);

/// What a remote range of process_vm_readv points at: a registered module (index + 1, and the address's guest vaddr
/// in it), the guest's main stack or the calling thread's, other mapped memory (a heap's, a file's), or nothing
/// mapped.
enum class MemoryClass : std::uint8_t { none, lib, stack, mapped, unmapped };
struct MemoryTarget {
    MemoryClass kind = MemoryClass::none;
    std::uint16_t module = 0;
    std::uint64_t offset = 0;
};

/// `address`'s target, the calling guest thread's stack found from `thread_pointer` (guest_thread_stack; 0 for none).
/// Reads the registry without a lock and asks the kernel whether the address is mapped (mach_vm_region).
MemoryTarget classify_address(std::uint64_t address, std::uint64_t thread_pointer);

/// A write to stderr by its shape: bionic's async-safe log falls back to writev(2, {tag, ": ", msg, "\n"}, 4) when
/// logd's socket does not connect ("log"), async_safe_fatal writes writev(2, {msg, "\n"}, 2) before that ("fatal");
/// any other write or writev to fd 2 is "raw". `tag` is the number of the first bionic_log_formats.h entry with the
/// write's tag, tag_program for the program's name (syslog's tag when the app named none, bionic's getprogname()) and
/// 0 for another tag or none; `format` the number of the bionic format the message matches (0 for none): the text
/// itself is never kept.
enum class StderrShape : std::uint8_t { none, log, fatal, raw };
inline constexpr std::uint16_t tag_program = 0xffff;
struct StderrWrite {
    StderrShape shape = StderrShape::none;
    std::uint16_t tag = 0;
    std::uint16_t format = 0;
};

/// The shape, tag and format of a write (`vectored` false: write(2, buffer, count)) or writev (`vectored` true:
/// writev(2, iov, count)) of the guest to fd 2, reading its vectors and texts with vm_read_overwrite (no fault).
/// `program_name` gives the program's name (proc::program_name), which a tag of no bionic format is checked
/// against, whole or after its last '/'; it is called only for such a tag.
StderrWrite classify_stderr_write(bool vectored, std::uint64_t buffer, std::uint64_t count,
                                  std::string (*program_name)() = nullptr);

/// A text packet the calling thread sent to logd's socket (sys_sockets.cpp, /dev/socket/logdw): bionic's async-safe log
/// sends there what it writes to fd 2 when the socket does not connect, so the ring shows the send as that write, shape
/// log with the tag's and the format's numbers. Kept for the thread until take_log_packet; the last of a send's
/// packets counts. `program_name` as classify_stderr_write's.
void note_log_packet(std::string_view tag, std::string_view message, std::string (*program_name)() = nullptr);

/// The calling thread's packet since the last take (shape none for none), which the take clears.
StderrWrite take_log_packet();

/// The number of the bionic format `message` matches (bionic_log_formats.h, index + 1), 0 for none: each literal
/// piece of the format in order, the first at the message's start and the last at its end, the conversions matching
/// anything; of several, the one with the most literal bytes, and a format without any never matches. `shape` log
/// looks at log formats of `tag` or of any tag, fatal at fatal formats. A fatal's log write (tag "libc") matches its
/// fatal format too.
std::uint16_t bionic_format_of(StderrShape shape, std::string_view tag, std::string_view message);

/// What a call adds to its class in the ring: for process_vm_readv, whether it read its own process, how many remote
/// ranges it gave and where the first one points; for a write or writev to fd 2, its shape (StderrWrite).
struct CallDetail {
    bool remote_self = false;
    std::uint16_t remote_ranges = 0;
    MemoryTarget target;
    StderrWrite stderr_write;
};

/// One slot of a thread's history, as the fault-history line shows it: a syscall's number, its result, the class of
/// the path or descriptor it used (FileClass::none for neither, `known` its known_paths number) and what CallDetail
/// adds; `calls` such calls in a row, the first of them the thread's call number `first` (1 for its first call).
struct SyscallEvent {
    std::int64_t result = 0;
    std::uint64_t first = 0;
    std::uint32_t calls = 0;
    std::uint16_t number = 0;
    std::uint16_t module = 0;
    FileClass file = FileClass::none;
    char entry[19] = {};
    LibraryForm form = LibraryForm::none;
    LibraryForm shown_form = LibraryForm::none;
    bool shown = false;
    std::uint8_t known = 0;
    CallDetail detail;
};

/// What a process did with a loaded library's file or an APK through its own syscalls (the runtime's loader opens and
/// maps libraries in host code, so none of its own work counts): opened it, read from it (calls and bytes), mapped
/// it. Lock-free, any thread.
enum class FileUse { open, read, map };
void note_file_use(FileClass file, std::uint16_t module, FileUse use, std::uint64_t bytes = 0);
struct FileUseCounts {
    std::uint64_t opens = 0;
    std::uint64_t reads = 0;
    std::uint64_t bytes = 0;
    std::uint64_t maps = 0;
};
/// The counts of the registered module `module` (index + 1) for FileClass::lib, of every APK for FileClass::apk.
FileUseCounts file_use(FileClass file, std::uint16_t module);
/// Zeroes the counts (tests).
void reset_file_use();

/// What the process had done when a fault went to the faulting thread's own signal handler (signals.cpp hand_fault):
/// its dl_iterate_phdr calls and where the latest was, and its use of the faulting library's file and of APKs. The
/// fault-history line of that fault shows these and not the counts at the line, to which the handler's own work (an
/// unwinder reading /proc/self/maps and files, walking the modules) adds.
struct HandOver {
    std::uint64_t pc = 0;          // the fault's; 0 for none
    std::uint64_t upto = 0;        // the thread's history count then
    std::uint64_t walk_calls = 0;  // apkrt_loader's walk_calls, walk_state, walk_at and walk_count then
    std::uint32_t walk_state = 0;
    std::uint32_t walk_at = 0;
    std::uint32_t walk_count = 0;
    FileUseCounts lib;             // file_use of the library at pc
    FileUseCounts apk;             // file_use of every APK
};

/// The counts now, for a fault at `pc` about to go to the thread's own handler with `upto` calls in its history.
/// Reads the module registry and ld-android.so's loader block (note_loader) without a lock; no allocation:
/// async-signal-safe.
HandOver hand_over_state(std::uint64_t pc, std::uint64_t upto);

/// A thread's last syscalls, a ring the thread writes at each syscall's end in a real session (record_syscall) and its
/// own signal handler reads (write_fault_history_line). `count` counts every syscall recorded, `slots` the slots used:
/// a call the same as the newest slot's (number, result, class; no CallDetail) adds to that slot's `calls`, so a spin
/// of one call (a clock_gettime loop) takes one slot; the newest slot is events[(slots - 1) % history_size]. While a
/// fault is with the thread's own handler (`in_handler`, signals.cpp: from the hand-over until the handler returns,
/// leaves or ends), record_syscall counts the calls in `handler_calls` and leaves the ring as it was, so the ring keeps
/// the calls that led up to the fault however many the handler makes; `hand_over` holds what the process had done then.
inline constexpr std::size_t history_size = 256;
struct SyscallHistory {
    std::uint64_t count = 0;
    std::uint64_t slots = 0;
    bool in_handler = false;
    std::uint64_t handler_calls = 0;  // since the latest fault went to the handler
    HandOver hand_over;
    SyscallEvent events[history_size];
};

/// The runtime's own syscalls start here (loader_syscalls.h's dlopen, dlsym and the others, guest_interface.h's
/// session, window and media calls): above Linux's numbers, made by the runtime's guest libraries, never by the app's
/// code. A history leaves them out, so an engine's thread that resolves thousands of functions or posts a frame at
/// every refresh keeps its own calls in the ring.
inline constexpr std::uint64_t first_runtime_syscall = 4096;

/// Records a syscall in `history`, the calling thread's own; no lock, no allocation. Not one of the runtime's own
/// (first_runtime_syscall and up): those are left out. A call while `in_handler` is only counted (handler_calls).
void record_syscall(SyscallHistory &history, std::uint64_t number, std::int64_t result, const PathClass &file,
                    const CallDetail &detail = {});

/// Whether syscalls are recorded (a real session's flag, as the fault-site line's), and setting it.
bool history_enabled();
void enable_history(bool enabled);

/// What the signal path knows of the library that faulted and of the faulting thread, for the fault-history line.
struct FaultHistory {
    std::uint64_t pc = 0;               // the fault's pc, which names the library
    bool sites_known = false;           // the library's container was found: the counts below hold
    std::uint32_t x18_islands = 0;      // what its converter rewrote (apk_container_info): x18 islands,
    std::uint32_t thread_pointer_reads = 0;   // thread pointer reads and writes,
    std::uint32_t thread_pointer_writes = 0;
    std::uint32_t syscalls = 0;               // svc sites
    std::uint32_t entry_hooks = 0;            // and entry hooks
    std::int64_t branch_words = -1;     // words of its r-x runs that branch into its stub area; -1 unknown
    const SyscallHistory *history = nullptr;  // the faulting thread's, null for none
    std::uint64_t upto = 0;             // history->count at the fault (a held fault's line is written later)
};

/// The fault-history line, ONE write() to `fd`, right after the fault-site line:
///   "E/apkrt: fault-history lib other sites x18 2 tp 0/0 svc 0 hooks 0 branch-words 3 phdr-walk 2 in 5/40 app
///    library 3 fault lib-file open 1 read 1/64 map 1 apk open 1 read 1/16 map 1 recent 57/57: 56@proc/self/maps=3
///    63@proc=64 56@dev/k1=19 63@dev/k1=256*2 113=0*20 ... 172=4242\n"
/// "lib" is the library's role (library_role), never its name. "sites": what the converter rewrote in the whole
/// library (x18 islands, thread pointer reads/writes, svc sites, entry hooks) and "branch-words" the words of its r-x
/// runs that branch into its stub area ("-" without them, "unknown" for a container without runs); "sites -" when its
/// container is not found. "phdr-walk": the calls of dl_iterate_phdr (note_loader; nothing without ld-android.so),
/// then after one where the latest is, "in <k>/<n>" (in the callback of object k of n, which may be the fault's),
/// "all <n>/<n>" or "stopped <k>/<n>" (its callback ended the walk), and that object as a frame names it (a kept
/// soname or "app library <n>"), " fault" when it is the faulting library. "lib-file": what the process did with the
/// library's own file through its syscalls (opened, read calls/bytes, mapped), "apk" the same for every APK (file_use).
/// "recent <shown>/<upto>": the faulting thread's
/// last syscalls before the fault, oldest first, the slots of its history still in the ring (as many as the line's
/// 8 KiB hold, the newest kept), <shown> the calls they hold; each slot "<number>[@<class>]=<result>[*<n>]": the class
/// of its path or descriptor ("proc/<entry>" for a path under /proc, "proc" for a descriptor of one, "sys", "dev",
/// "lib-fault" for the faulting library's file, "lib-<role>" for another library's, "apk", "code", "data", "other",
/// "rel", then "/k<n>" for a path or descriptor of known_paths' entry n), the result "e<errno>" for an error, decimal
/// up to 65535, else "0x<hex>", then "*<n>" for n such calls in a row. A library's path adds its form and
/// whether it is the name the guest sees for it: "lib-other/bare/shown-app" (the bare name, where Minato shows an
/// /data/app path), "lib-other/app/shown" (that very name); forms "bare", "system", "apex", "app", "apk", "other",
/// "shown-none" before the module is named. process_vm_readv: "vm-self/<target>" or "vm-other" (another pid), the
/// target of its first remote range "lib-fault+0x<vaddr>", "lib-<role>+0x<vaddr>", "stack", "mapped", "unmapped" or
/// "-" (none read), then "/x<n>" for n remote ranges past one. A write or writev to fd 2: "stderr/log/<tag>/f<n>",
/// "stderr/fatal/f<n>" or "stderr/raw", the tag one of bionic's ("libc"), "proc" for the program's name (syslog's
/// tag when the app named none) or "tag?", f<n> bionic_log_formats.h's entry
/// n, "f?" for none. " after <n>" follows <upto> when
/// the thread made n more syscalls before the line. " handler <n>" follows them for the fault the thread's own handler
/// had (its history's hand_over is at this pc and count: the handler's line or the same load faulting right after its
/// return): its n calls, which the ring left out, and "phdr-walk", "lib-file" and "apk" as they were when the fault
/// went to it (SyscallHistory, HandOver). "recent -" without a history. Resolves
/// the library over the lock-free registry; no allocation, no lock: async-signal-safe. Nothing is written for a pc in
/// no registered module.
void write_fault_history_line(int fd, const FaultHistory &fault);

// --- The fault-back line (how a fault came back from the app's own handler) -----------------------------------------

/// How a guest's fault that the runtime handed to the app's own signal handler came back (signals.cpp): the handler
/// returned by rt_sigreturn, to the faulting pc (`value` 0) or `value` bytes from it; it left its frame without
/// rt_sigreturn (a siglongjmp or a throw: a syscall of the thread lies outside the handler's stack); the same fault
/// came again at the same pc right after a return to it (`value` times so far); the handler faulted itself (`value`
/// the signal, which reached a handler again); the thread or the process ended in the handler (`value` the status);
/// or the process died by signal `value` in the handler or right after a return to the faulting pc.
enum class FaultBackHow : std::uint8_t {
    returned,
    left,
    refault,
    faulted_in_handler,
    exit_thread,
    exit,
    died_in_handler,
    died_after_return,
};
struct FaultBack {
    std::uint32_t number = 0;    // the fault's number among those handed to a handler in the process, from 1
    int signal = 0;
    int code = 0;
    FaultBackHow how = FaultBackHow::returned;
    std::int64_t value = 0;
    std::uint32_t syscalls = 0;  // the syscalls the handler made (since the fault's latest hand-over)
};

/// The fault-back line, ONE write() to `fd`, numbers only, never a name or an address:
///   "E/apkrt: fault-back 1 sig 11 code 1 returned pc same syscalls 3\n"
/// after the code: "returned pc same", "returned pc +<n>" or "returned pc -<n>" (bytes, below 1 MiB), "returned pc
/// far", "left", "refault <n>", "faulted-in-handler sig <s>", "exit-thread <status>", "exit <status>", "died sig <s>
/// in-handler" or "died sig <s> after-return"; "syscalls <n>" the syscalls the handler made. Async-signal-safe.
void write_fault_back_line(int fd, const FaultBack &back);

/// Notes the mapping that holds a guest's abort message: bionic's android_set_abort_message maps it, names it "abort
/// message" with prctl (syscalls.cpp), and writes two magic words, the size and the text into it, as debuggerd reads
/// them on Android. The first one stands, as bionic keeps only the first message. Lock-free, any thread.
void note_abort_message(std::uint64_t mapping);

/// Forgets the noted mapping (tests).
void reset_abort_message();

/// What the signal path knows of a guest's death by SIGABRT, for its abort-site line.
struct AbortSite {
    std::uint64_t pc = 0;            // where the guest stands: in abort's raise, after its syscall
    std::uint64_t fp = 0;            // its x29, where the frame-pointer chain starts
    const char *output = nullptr;    // the guest's last line on stdout or stderr, nullptr for none
    std::size_t output_length = 0;
};

/// The abort-site line, ONE write() to `fd`, for a guest's death by SIGABRT, which names nothing on its own:
///   "E/apkrt: abort-site pc <frame> frames #0 <frame> #1 <frame> ... message \"<text>\" output \"<line>\"\n"
/// pc and up to 8 frames of the frame-pointer chain from fp as format_frame names them, over the lock-free registry
/// (resolve_registered): a library on the allow list by name, any other as "app library N", never its name. message:
/// the text of the noted abort message (note_abort_message) when its magic words hold, "-" without one. output: the
/// guest's last line on stdout or stderr, "-" for none. Both masked: printable ASCII only ('?' for any other byte, '\''
/// for '"'), a word that starts with '/' as "<path>", at most 160 bytes each. The mapping is read with
/// vm_read_overwrite, so a bad one reads as none; no allocation, no lock: async-signal-safe.
void write_abort_site_line(int fd, const AbortSite &site);

}  // namespace apkrt::crash
