#include "crash_report.h"

#include "APKRuntime/guest_interface.h"
#include "bionic_log_formats.h"

#include <atomic>
#include <climits>
#include <cstddef>
#include <cstring>

#include <fcntl.h>
#include <mach/mach.h>
#include <pthread.h>
#include <unistd.h>

namespace apkrt::crash {
namespace {

using std::string_view;

// Engine, Android and Minato libraries whose name may appear in a crash record; any other library is written
// as "app library N" (privacy). Sorted by byte value, unique, basenames only: no "lib" prefix, no ".so". "[vdso]" is
// the vDSO's name in /proc/self/maps, which the exit record's frames take (process_exit.cpp).
constexpr string_view keep_libs[] = {
    "EGL", "GLESv1_CM", "GLESv2", "GLESv3", "OpenSLES", "SDL2", "SDL3", "[vdso]",
    "aaudio", "android", "android_runtime", "apkrt", "app", "art",
    "c", "c++", "c++_shared", "camera2ndk", "cocos2d", "crashlytics", "crypto",
    "dl", "flutter", "fmod", "gdx", "godot_android", "hermes", "hwui",
    "icu", "il2cpp", "jnigraphics", "jsc", "ld-android", "linker64", "log",
    "m", "main", "mediandk", "minato-vdso", "mono", "monosgen-2.0", "nativeloader", "nativewindow",
    "openal", "python", "renpython", "sqlite", "ssl", "unity", "v8", "vulkan", "z"};

// Of those, the names kept by a bare prefix: a soname that merely starts with one (e.g. "python3.11",
// "icuuc", "v8android", "fmodstudio") is kept. The others match only exactly or followed by '_' '-' or '.'.
constexpr string_view prefix_libs[] = {"cocos2d", "crashlytics", "fmod", "gdx", "icu", "mono", "python", "v8"};

bool starts_with(string_view s, string_view p) { return s.size() >= p.size() && s.substr(0, p.size()) == p; }

bool kept_name(string_view name) {
    for (const string_view k : keep_libs) {
        if (name == k) return true;
        if (name.size() > k.size() && starts_with(name, k)) {
            const char c = name[k.size()];
            if (c == '_' || c == '-' || c == '.') return true;
        }
    }
    for (const string_view k : prefix_libs)
        if (starts_with(name, k)) return true;
    return false;
}

// Async-signal-safe buffer appends: no allocation, bounded by `cap`.
void append(char *out, std::size_t cap, std::size_t &at, string_view text) {
    for (char c : text)
        if (at < cap) out[at++] = c;
}

void append_decimal(char *out, std::size_t cap, std::size_t &at, unsigned long value) {
    char digits[20];
    int count = 0;
    do {
        digits[count++] = static_cast<char>('0' + value % 10);
        value /= 10;
    } while (value != 0);
    while (count > 0 && at < cap) out[at++] = digits[--count];
}

void append_hex(char *out, std::size_t cap, std::size_t &at, std::uint64_t value) {
    char digits[16];
    int count = 0;
    do {
        digits[count++] = "0123456789abcdef"[value & 0xf];
        value >>= 4;
    } while (value != 0);
    while (count > 0 && at < cap) out[at++] = digits[--count];
}

/// FNV-1a over `text`, never 0 (a module's 0 is "not named yet").
std::uint64_t text_hash(string_view text) {
    std::uint64_t hash = 14695981039346656037u;
    for (const char c : text) hash = (hash ^ static_cast<unsigned char>(c)) * 1099511628211u;
    return hash != 0 ? hash : 1;
}

}  // namespace

bool kept_soname(string_view soname) {
    string_view name = soname;
    if (starts_with(name, "lib")) name.remove_prefix(3);
    if (const auto so = name.find(".so"); so != string_view::npos) name = name.substr(0, so);
    return kept_name(name);
}

std::span<const string_view> keep_libs_list() { return keep_libs; }

void format_frame(char *out, std::size_t cap, std::size_t &at, std::uint64_t address, const Module &module) {
    if (!module.found) {
        append(out, cap, at, "0x");
        append_hex(out, cap, at, address);
        return;
    }
    if (kept_soname(module.soname)) {
        append(out, cap, at, module.soname);
    } else {
        append(out, cap, at, "app library ");
        append_decimal(out, cap, at, static_cast<unsigned long>(module.app_index));
    }
    append(out, cap, at, "+0x");
    append_hex(out, cap, at, address - module.base);
}

Module resolve_in_objects(std::uint64_t address, std::span<const LoadedObject> objects) {
    int app = 0;  // counts the non-listed objects in load order, for "app library N"
    for (const LoadedObject &object : objects) {
        const bool kept = kept_soname(object.soname);
        if (!kept) ++app;
        if (address >= object.image_begin && address < object.image_end)
            return {.found = true, .base = object.bias, .soname = object.soname, .app_index = kept ? 0 : app};
    }
    return {.found = false};
}

namespace {

// The append-only registry a signal handler reads without a lock or allocation (the signal-frames path). Modules are
// never unloaded (ADR-0003), so the loader only appends: it writes an entry, then releases the count; a reader
// acquires the count and iterates [0, count). The loader serializes loads under its own lock, so there is one writer.
struct RegisteredModule {
    std::uint64_t image_begin = 0;
    std::uint64_t image_end = 0;
    std::uint64_t bias = 0;
    char soname[64] = {};  // a bounded copy: the loader's name is a view into a transient buffer (loader.cpp realpath)
    std::size_t soname_size = 0;
    // The name the guest sees for it (name_module), set after the entry is published: its hash (0 before) and form.
    std::atomic<std::uint64_t> shown_hash{0};
    std::atomic<LibraryForm> shown_form{LibraryForm::none};
};
constexpr std::size_t max_modules = 512;
RegisteredModule registered_modules[max_modules];
std::atomic<std::size_t> registered_count{0};

}  // namespace

void register_module(std::uint64_t image_begin, std::uint64_t image_end, std::uint64_t bias, string_view soname) {
    const std::size_t at = registered_count.load(std::memory_order_relaxed);  // one writer: the loader, under its lock
    if (at >= max_modules) return;  // full: the signal path shows these addresses bare, never a wrong name
    RegisteredModule &module = registered_modules[at];
    module.image_begin = image_begin;
    module.image_end = image_end;
    module.bias = bias;
    const std::size_t size = soname.size() < sizeof module.soname ? soname.size() : sizeof module.soname - 1;
    std::memcpy(module.soname, soname.data(), size);  // copied, so the caller's view need not outlive the call
    module.soname[size] = '\0';
    module.soname_size = size;
    module.shown_hash.store(0, std::memory_order_relaxed);  // an entry reused after reset_modules (tests)
    module.shown_form.store(LibraryForm::none, std::memory_order_relaxed);
    registered_count.store(at + 1, std::memory_order_release);  // the entry is complete before the count is seen
}

Module resolve_registered(std::uint64_t address, void *) {
    const std::size_t count = registered_count.load(std::memory_order_acquire);
    int app = 0;  // as resolve_in_objects: the non-listed modules in load order
    for (std::size_t index = 0; index < count; ++index) {
        const RegisteredModule &module = registered_modules[index];
        const string_view soname(module.soname, module.soname_size);
        const bool kept = kept_soname(soname);
        if (!kept) ++app;
        if (address >= module.image_begin && address < module.image_end)
            return {.found = true, .base = module.bias, .soname = soname, .app_index = kept ? 0 : app};
    }
    return {.found = false};
}

void reset_modules() { registered_count.store(0, std::memory_order_release); }

namespace {
std::atomic<const std::uint64_t *> heap_window_base_at{nullptr};
std::atomic<const std::uint64_t *> heap_window_size_at{nullptr};
}  // namespace

void note_heap_window(const std::uint64_t *base, const std::uint64_t *size) {
    heap_window_size_at.store(size, std::memory_order_release);
    heap_window_base_at.store(base, std::memory_order_release);
}

namespace {
std::atomic<std::uint64_t> noted_stack_low{0};
std::atomic<std::uint64_t> noted_stack_high{0};
std::atomic<std::uint64_t> noted_stack_guard{0};
}  // namespace

void note_main_stack(std::uint64_t low, std::uint64_t high, std::uint64_t guard) {
    noted_stack_low.store(low, std::memory_order_relaxed);
    noted_stack_guard.store(guard, std::memory_order_relaxed);
    noted_stack_high.store(high, std::memory_order_release);
}

void main_stack(std::uint64_t &low, std::uint64_t &high, std::uint64_t &guard) {
    high = noted_stack_high.load(std::memory_order_acquire);
    low = noted_stack_low.load(std::memory_order_relaxed);
    guard = noted_stack_guard.load(std::memory_order_relaxed);
}

namespace {

/// One kept return. `sequence` is the return's number + 1 once the other fields hold it, 0 while they are written.
struct KeptReturn {
    std::atomic<std::uint64_t> sequence{0};
    std::atomic<std::uint64_t> value{0};
    std::atomic<std::uint64_t> function{0};
    std::atomic<std::uint64_t> thread{0};
};
KeptReturn kept_returns[return_ring_size];
std::atomic<std::uint64_t> returns_kept{0};

std::uint64_t this_thread() { return reinterpret_cast<std::uint64_t>(::pthread_self()); }

}  // namespace

void record_return(std::uint32_t function, std::uint64_t value) {
    if (value - return_kept_low >= return_kept_high - return_kept_low) return;
    const std::uint64_t number = returns_kept.fetch_add(1, std::memory_order_relaxed);
    KeptReturn &slot = kept_returns[number % return_ring_size];
    // A seqlock's writer: the 0 is visible before any of the new fields (the fence keeps arm64 from showing a field
    // first), so a reader that sees a new field sees its sequence change too and drops the entry (find_return).
    slot.sequence.store(0, std::memory_order_relaxed);
    std::atomic_thread_fence(std::memory_order_release);
    slot.value.store(value, std::memory_order_relaxed);
    slot.function.store(function, std::memory_order_relaxed);
    slot.thread.store(this_thread(), std::memory_order_relaxed);
    slot.sequence.store(number + 1, std::memory_order_release);
}

ReturnOrigin find_return(std::uint64_t value) {
    ReturnOrigin origin;
    const std::uint64_t kept = returns_kept.load(std::memory_order_acquire);
    const std::uint64_t wrapped = kept / return_ring_size;
    origin.wrapped = wrapped;
    std::uint64_t newest = 0;
    for (const KeptReturn &slot : kept_returns) {
        const std::uint64_t sequence = slot.sequence.load(std::memory_order_acquire);
        if (sequence <= newest || slot.value.load(std::memory_order_relaxed) != value) continue;
        const std::uint64_t function = slot.function.load(std::memory_order_relaxed);
        const std::uint64_t thread = slot.thread.load(std::memory_order_relaxed);
        std::atomic_thread_fence(std::memory_order_acquire);
        if (slot.sequence.load(std::memory_order_relaxed) != sequence) continue;  // rewritten meanwhile
        newest = sequence;
        origin = {.found = true,
                  .function = static_cast<std::uint32_t>(function),
                  .age = kept > sequence ? kept - sequence : 0,
                  .same_thread = thread == this_thread(),
                  .wrapped = wrapped};
    }
    return origin;
}

void reset_returns() {
    returns_kept.store(0, std::memory_order_relaxed);
    for (KeptReturn &slot : kept_returns) slot.sequence.store(0, std::memory_order_relaxed);
}

void heap_window(std::uint64_t &base, std::uint64_t &size) {
    const std::uint64_t *base_at = heap_window_base_at.load(std::memory_order_acquire);
    const std::uint64_t *size_at = heap_window_size_at.load(std::memory_order_acquire);
    // ART sets the two once, before any object exists; read them as the guest left them.
    base = base_at != nullptr ? *static_cast<const volatile std::uint64_t *>(base_at) : 0;
    size = size_at != nullptr && base != 0 ? *static_cast<const volatile std::uint64_t *>(size_at) : 0;
}

namespace {

/// The name for a Linux signal number the diagnostic reports, or null for one it does not (then "SIG<n>").
const char *fault_signal_name(int signal) {
    switch (signal) {
        case 4: return "SIGILL";
        case 5: return "SIGTRAP";
        case 6: return "SIGABRT";
        case 7: return "SIGBUS";
        case 8: return "SIGFPE";
        case 11: return "SIGSEGV";
        default: return nullptr;
    }
}

}  // namespace

void write_fault_line(int fd, int signal, int code, std::uint64_t fault_address, std::uint64_t pc) {
    char line[256];  // the longest line (a 63-char soname, a negative code, two 16-digit addresses) fits with room
    std::size_t at = 0;
    append(line, sizeof line, at, "E/apkrt: fault ");
    if (const char *name = fault_signal_name(signal)) {
        append(line, sizeof line, at, name);
    } else {
        append(line, sizeof line, at, "SIG");
        append_decimal(line, sizeof line, at, static_cast<unsigned long>(signal));
    }
    append(line, sizeof line, at, " code ");
    if (code < 0) {  // a raised signal's si_code (SI_QUEUE, SI_TKILL) is negative; a fault's is positive
        append(line, sizeof line, at, "-");
        append_decimal(line, sizeof line, at, static_cast<unsigned long>(-static_cast<long>(code)));
    } else {
        append_decimal(line, sizeof line, at, static_cast<unsigned long>(code));
    }
    append(line, sizeof line, at, " at ");
    format_frame(line, sizeof line, at, pc, resolve_registered(pc, nullptr));
    append(line, sizeof line, at, ", addr 0x");
    append_hex(line, sizeof line, at, fault_address);
    append(line, sizeof line, at, ", to the app's handler\n");
    static_cast<void>(::write(fd, line, at));
}

int write_backtrace(char *out, std::size_t cap, std::size_t &at, std::uint64_t fp, int limit,
                    Module (*resolve)(std::uint64_t, void *), void *ctx) {
    int written = 0;
    std::uint64_t frame = fp;
    for (int depth = 0; depth < limit && frame != 0 && frame % 8 == 0; ++depth) {
        // The guest's frame record {caller's frame, return address}, read without a fault: a chain may lead to
        // a page the process cannot read (a guard page, a thread's stack end), where the backtrace ends.
        std::uint64_t record[2] = {0, 0};
        vm_size_t read = 0;  // vm_read_overwrite: iOS's SDK has no mach_vm.h
        if (::vm_read_overwrite(::mach_task_self(), static_cast<vm_address_t>(frame), sizeof record,
                                reinterpret_cast<vm_address_t>(record), &read) != KERN_SUCCESS ||
            read != sizeof record) {
            break;
        }
        const std::uint64_t return_address = record[1];
        if (return_address == 0) break;
        append(out, cap, at, "#");
        append_decimal(out, cap, at, static_cast<unsigned long>(written));
        append(out, cap, at, " ");
        format_frame(out, cap, at, return_address, resolve(return_address, ctx));
        append(out, cap, at, "\n");
        ++written;
        // The chain goes up the stack: a caller's frame lies above, and not far (a broken chain ends here).
        const std::uint64_t caller = record[0];
        if (caller <= frame || caller - frame > (1u << 20)) break;
        frame = caller;
    }
    return written;
}

namespace {

/// A load or store as the fault's form names it.
struct Access {
    const char *kind = "load";  // "load", "store" or "prefetch"
    const char *size = "";      // "byte", "half", "word", "double", "simd", "pair-word", "pair-double", "pair-simd"
    const char *mode = "";      // the addressing mode
    int base = -1;              // Rn (31: sp); -1 for a literal, whose base is the pc
    int index = -1;             // Rm of a register offset (31: xzr)
    std::int64_t imm = 0;       // the offset the address adds (0 for a post-index, which adds it afterwards)
    unsigned shift = 0;         // a register offset's shift
    unsigned extend = 3;        // a register offset's option: 2 UXTW, 3 LSL, 6 SXTW, 7 SXTX
    bool computable = false;    // whether base (+ index) + imm is the address the access starts at
    bool has_imm = false;       // whether imm is part of the address (not for a post-index or a register offset)
};

constexpr const char *access_sizes[] = {"byte", "half", "word", "double"};

std::int64_t sign_extend(std::uint64_t value, unsigned bits) {
    const std::uint64_t sign = std::uint64_t{1} << (bits - 1);
    return static_cast<std::int64_t>((value ^ sign) - sign);
}

/// A general load or store's kind from its opc (load/store register forms, not SIMD).
const char *general_kind(unsigned size, unsigned opc) {
    if (opc == 0) return "store";
    return size == 3 && opc == 2 ? "prefetch" : "load";
}

/// Decodes the A64 loads and stores whose address a register gives (ARM ARM C4.1.66 and C4.1.94 classes); false for
/// any other word.
bool decode_access(std::uint32_t w, Access &a) {
    const unsigned size = w >> 30;
    const bool simd = ((w >> 26) & 1u) != 0;
    const auto rn = static_cast<int>((w >> 5) & 31u);
    const unsigned opc = (w >> 22) & 3u;
    const unsigned scale = simd && (opc & 2u) != 0 ? 4u : size;
    if ((w & 0x3B00'0000u) == 0x3900'0000u) {  // register, unsigned immediate
        a.kind = simd ? ((opc & 1u) != 0 ? "load" : "store") : general_kind(size, opc);
        a.size = simd ? "simd" : access_sizes[size];
        a.mode = "unsigned-offset";
        a.base = rn;
        a.imm = static_cast<std::int64_t>(std::uint64_t{(w >> 10) & 0xfffu} << scale);
        a.computable = true;
        a.has_imm = true;
        return true;
    }
    if ((w & 0x3B20'0000u) == 0x3800'0000u) {  // register, 9-bit signed immediate
        constexpr const char *modes[] = {"unscaled", "post-index", "unprivileged", "pre-index"};
        const unsigned type = (w >> 10) & 3u;
        a.kind = simd ? ((opc & 1u) != 0 ? "load" : "store") : general_kind(size, opc);
        a.size = simd ? "simd" : access_sizes[size];
        a.mode = modes[type];
        a.base = rn;
        a.imm = type == 1 ? 0 : sign_extend((w >> 12) & 0x1ffu, 9);
        a.computable = true;
        a.has_imm = type != 1;
        return true;
    }
    if ((w & 0x3B20'0C00u) == 0x3820'0800u) {  // register, register offset
        a.kind = simd ? ((opc & 1u) != 0 ? "load" : "store") : general_kind(size, opc);
        a.size = simd ? "simd" : access_sizes[size];
        a.mode = "register-offset";
        a.base = rn;
        a.index = static_cast<int>((w >> 16) & 31u);
        a.extend = (w >> 13) & 7u;
        a.shift = ((w >> 12) & 1u) != 0 ? scale : 0;
        a.computable = true;
        return true;
    }
    if ((w & 0x3B20'0C00u) == 0x3820'0000u && !simd) {  // atomic memory operation (LDADD, SWP, ...)
        a.kind = "atomic";
        a.size = access_sizes[size];
        a.mode = "atomic";
        a.base = rn;
        a.computable = true;
        return true;
    }
    if ((w & 0x3A00'0000u) == 0x2800'0000u) {  // pair
        constexpr const char *modes[] = {"pair-no-allocate", "pair-post-index", "pair-offset", "pair-pre-index"};
        const unsigned type = (w >> 23) & 3u;
        const unsigned pair_scale = simd ? 2u + size : 2u + (size >> 1);
        a.kind = ((w >> 22) & 1u) != 0 ? "load" : "store";
        a.size = simd ? "pair-simd" : (size >> 1) != 0 ? "pair-double" : "pair-word";
        a.mode = modes[type];
        a.base = rn;
        a.imm = type == 1 ? 0 : sign_extend((w >> 15) & 0x7fu, 7) * (std::int64_t{1} << pair_scale);
        a.computable = true;
        a.has_imm = type != 1;
        return true;
    }
    if ((w & 0x3B00'0000u) == 0x1800'0000u) {  // literal: pc-relative, no base register
        a.kind = (w >> 30) == 3 && !simd ? "prefetch" : "load";
        a.size = simd ? "simd" : (w >> 30) == 1 ? "double" : "word";
        a.mode = "literal";
        a.imm = sign_extend((w >> 5) & 0x7ffffu, 19) * 4;
        a.has_imm = true;  // from the pc
        return true;
    }
    if ((w & 0x3F00'0000u) == 0x0800'0000u) {  // exclusive or ordered (LDXR, LDAR, STLR, CAS, ...)
        a.kind = ((w >> 22) & 1u) != 0 ? "load" : "store";
        a.size = access_sizes[size];
        a.mode = "exclusive";
        a.base = rn;
        a.computable = true;
        return true;
    }
    if ((w & 0xBE00'0000u) == 0x0C00'0000u) {  // SIMD structures (LD1..LD4, ST1..ST4)
        a.kind = ((w >> 22) & 1u) != 0 ? "load" : "store";
        a.size = "simd";
        a.mode = "simd-structure";
        a.base = rn;
        a.computable = true;
        return true;
    }
    return false;
}

void append_register(char *out, std::size_t cap, std::size_t &at, int number, const char *thirty_one) {
    if (number == 31) {
        append(out, cap, at, thirty_one);
        return;
    }
    append(out, cap, at, "x");
    append_decimal(out, cap, at, static_cast<unsigned long>(number));
}

/// The registers among x0..x30 that hold `value`, as "x1,x18", or "-" for none.
void append_registers_holding(char *out, std::size_t cap, std::size_t &at, const std::uint64_t (&registers)[31],
                              std::uint64_t value) {
    bool any = false;
    for (int number = 0; number < 31; ++number) {
        if (registers[number] != value) continue;
        if (any) append(out, cap, at, ",");
        append_register(out, cap, at, number, "");
        any = true;
    }
    if (!any) append(out, cap, at, "-");
}

/// The faulting word's form: kind, size, addressing mode, base and index registers with their values. `has_base` and
/// `base_value`: whether it reads through a base register, and that register's value (sp's for sp).
void append_form(char *out, std::size_t cap, std::size_t &at, const FaultSite &site, bool &has_base,
                 std::uint64_t &base_value) {
    has_base = false;
    if (!site.instruction_read) {
        append(out, cap, at, "unreadable");
        return;
    }
    Access a;
    if (!decode_access(site.instruction, a)) {
        append(out, cap, at, "none");
        return;
    }
    append(out, cap, at, a.kind);
    append(out, cap, at, " ");
    append(out, cap, at, a.size);
    append(out, cap, at, " ");
    append(out, cap, at, a.mode);
    if (a.base >= 0) {
        append(out, cap, at, " base ");
        append_register(out, cap, at, a.base, "sp");
        has_base = true;
        base_value = a.base == 31 ? site.sp : site.registers[a.base];
        append(out, cap, at, "=0x");
        append_hex(out, cap, at, base_value);
    }
    if (a.has_imm) {
        append(out, cap, at, a.imm < 0 ? " imm -0x" : " imm 0x");
        append_hex(out, cap, at, a.imm < 0 ? 0 - static_cast<std::uint64_t>(a.imm) : static_cast<std::uint64_t>(a.imm));
    }
    if (a.index >= 0) {
        append(out, cap, at, " index ");
        append_register(out, cap, at, a.index, "xzr");
        if (a.index != 31) {
            append(out, cap, at, "=0x");
            append_hex(out, cap, at, site.registers[a.index]);
        }
        if (a.extend != 3 || a.shift != 0) {  // anything but a plain 64-bit index: its extend, then its shift
            constexpr const char *extends[] = {"uxtb", "uxth", "uxtw", "lsl", "sxtb", "sxth", "sxtw", "sxtx"};
            append(out, cap, at, " ");
            append(out, cap, at, extends[a.extend & 7u]);
            if (a.shift != 0) {
                append(out, cap, at, " ");
                append_decimal(out, cap, at, a.shift);
            }
        }
    }
}

/// What the base's value is among the small numbers Minato hands a guest where Android hands an address (FaultSite,
/// crash_report.h's base-is): every class that matches, comma-separated. fcntl(F_GETFD) is async-signal-safe.
void append_base_class(char *out, std::size_t cap, std::size_t &at, const FaultSite &site, bool has_base,
                       std::uint64_t value) {
    if (!has_base) {
        append(out, cap, at, "-");
        return;
    }
    if (value == 0) {
        append(out, cap, at, "null");
        return;
    }
    constexpr std::uint64_t four_gib = std::uint64_t{1} << 32;
    const std::uint64_t pid = site.pid > 0 ? static_cast<std::uint64_t>(site.pid) : 0;
    const std::uint64_t last_tid = site.last_tid > 0 ? static_cast<std::uint64_t>(site.last_tid) : 0;
    const bool classes[] = {
        site.heap_window_size != 0 && value < site.heap_window_size && (value & 7u) == 0,  // an ART reference
        pid != 0 && value == pid,
        pid != 0 && value > pid && value <= last_tid,
        value <= INT_MAX && ::fcntl(static_cast<int>(value), F_GETFD) != -1,
        value < four_gib && (value & 3u) == 2,  // ART's kGlobal
        value < four_gib && (value & 3u) == 3,  // kWeakGlobal
        value >= four_gib && (value & 3u) == 1,  // kLocal: an entry's address with the kind in its low bits
    };
    constexpr const char *names[] = {"heap-ref", "pid", "tid", "fd", "jni-global", "jni-weak", "jni-local"};
    bool any = false;
    for (std::size_t index = 0; index < std::size(names); ++index) {
        if (!classes[index]) continue;
        if (any) append(out, cap, at, ",");
        append(out, cap, at, names[index]);
        any = true;
    }
    if (!any) append(out, cap, at, "none");
}

// The engines' and runtimes' own libraries among the allow list (keep_libs), by role: everything else is "other".
constexpr string_view engine_libs[] = {"SDL2", "SDL3", "cocos2d", "flutter", "fmod", "gdx", "godot_android", "hermes",
                                       "jsc", "main", "mono", "monosgen-2.0", "openal", "python", "renpython", "unity",
                                       "v8"};

/// The library's name without "lib" and ".so", as kept_soname compares it.
string_view bare_name(string_view soname) {
    if (starts_with(soname, "lib")) soname.remove_prefix(3);
    if (soname.size() > 3 && soname.substr(soname.size() - 3) == ".so") soname.remove_suffix(3);
    return soname;
}

void append_offset(char *out, std::size_t cap, std::size_t &at, std::uint64_t address, const Module &module) {
    append(out, cap, at, "+0x");
    append_hex(out, cap, at, address - module.base);
}

/// " <name> <bytes>/<usable>": the bytes from `floor` (the guard's top) up to `sp`, "-<bytes>" below it, of `usable`.
void append_stack_room(char *out, std::size_t cap, std::size_t &at, const char *name, std::uint64_t sp,
                       std::uint64_t floor, std::uint64_t usable) {
    append(out, cap, at, name);
    if (sp < floor) {
        append(out, cap, at, "-");
        append_decimal(out, cap, at, static_cast<unsigned long>(floor - sp));
    } else {
        append_decimal(out, cap, at, static_cast<unsigned long>(sp - floor));
    }
    append(out, cap, at, "/");
    append_decimal(out, cap, at, static_cast<unsigned long>(usable));
}

/// The stack sp is on (write_fault_site_line): the main stack with its guard, else the thread's bionic stack, whose
/// range starts with its guard.
void append_stack(char *out, std::size_t cap, std::size_t &at, const FaultSite &site) {
    const std::uint64_t sp = site.sp;
    if (site.main_stack_high > site.main_stack_low && sp + site.main_stack_guard >= site.main_stack_low &&
        sp < site.main_stack_high) {
        append_stack_room(out, cap, at, " sp-main ", sp, site.main_stack_low,
                          site.main_stack_high - site.main_stack_low);
    } else if (site.thread_stack_base != 0 && site.thread_stack_size > site.thread_stack_guard &&
               sp >= site.thread_stack_base && sp - site.thread_stack_base < site.thread_stack_size) {
        append_stack_room(out, cap, at, " sp-thread ", sp, site.thread_stack_base + site.thread_stack_guard,
                          site.thread_stack_size - site.thread_stack_guard);
    } else {
        append(out, cap, at, " sp-stack none");
    }
}

}  // namespace

const char *library_role(string_view soname) {
    const string_view name = bare_name(soname);
    if (name == "il2cpp" || starts_with(name, "il2cpp_") || starts_with(name, "il2cpp-")) return "IL2CPP";
    if (!kept_soname(soname)) return "other";
    for (const string_view engine : engine_libs) {
        if (name == engine) return "engine";
        if (name.size() > engine.size() && starts_with(name, engine)) {
            const char next = name[engine.size()];
            if (next == '_' || next == '-' || next == '.') return "engine";
        }
    }
    for (const string_view prefix : {string_view("cocos2d"), string_view("fmod"), string_view("gdx"),
                                      string_view("mono"), string_view("python"), string_view("v8")}) {
        if (starts_with(name, prefix)) return "engine";
    }
    return "other";
}

void write_fault_site_line(int fd, const FaultSite &site) {
    const Module module = resolve_registered(site.pc, nullptr);
    if (!module.found) return;
    char line[1536];  // the longest: 31 registers in both lists, every form field and 32 register values
    std::size_t at = 0;
    constexpr std::size_t cap = sizeof line;
    append(line, cap, at, "E/apkrt: fault-site ");
    const char *name = fault_signal_name(site.signal);
    append(line, cap, at, name != nullptr ? name : "SIG?");
    append(line, cap, at, " lib ");
    append(line, cap, at, library_role(module.soname));
    append(line, cap, at, " pc ");
    append_offset(line, cap, at, site.pc, module);
    append(line, cap, at, " lr ");
    const Module caller = resolve_registered(site.lr, nullptr);
    if (caller.found && caller.base == module.base) {
        append_offset(line, cap, at, site.lr, caller);
    } else if (caller.found) {
        append(line, cap, at, library_role(caller.soname));
        append(line, cap, at, " ");
        append_offset(line, cap, at, site.lr, caller);
    } else {
        append(line, cap, at, "0x");
        append_hex(line, cap, at, site.lr);
    }
    append(line, cap, at, " far 0x");
    append_hex(line, cap, at, site.far);
    append(line, cap, at, " x18 0x");
    append_hex(line, cap, at, site.registers[18]);
    append(line, cap, at, " gx18 0x");
    append_hex(line, cap, at, site.guest_x18);
    append(line, cap, at, site.guest_x18_renamed ? " rename" : " slot11");
    append(line, cap, at, " zero ");
    append_registers_holding(line, cap, at, site.registers, 0);
    append(line, cap, at, " far-in ");
    append_registers_holding(line, cap, at, site.registers, site.far);
    append(line, cap, at, " rewritten-words ");
    if (site.rewritten_words < 0) {
        append(line, cap, at, "unknown");
    } else {
        append_decimal(line, cap, at, static_cast<unsigned long>(site.rewritten_words));
    }
    append(line, cap, at, " form ");
    bool has_base = false;
    std::uint64_t base_value = 0;
    append_form(line, cap, at, site, has_base, base_value);
    append(line, cap, at, " base-is ");
    append_base_class(line, cap, at, site, has_base, base_value);
    append(line, cap, at, " base-from ");
    if (!has_base) {
        append(line, cap, at, "-");
    } else {
        const ReturnOrigin origin = find_return(base_value);
        if (!origin.found) {
            append(line, cap, at, "none");
        } else {
            append(line, cap, at, "syscall ");
            append_decimal(line, cap, at, origin.function & ~return_st_size);
            if ((origin.function & return_st_size) != 0) append(line, cap, at, " st_size");
            append(line, cap, at, " age ");
            append_decimal(line, cap, at, static_cast<unsigned long>(origin.age));
            append(line, cap, at, origin.same_thread ? " thread same" : " thread other");
        }
        append(line, cap, at, " (ring wrapped ");
        append_decimal(line, cap, at, static_cast<unsigned long>(origin.wrapped));
        append(line, cap, at, ")");
    }
    append(line, cap, at, " heap-window ");
    if (site.heap_window_base != 0) {
        append(line, cap, at, "0x");
        append_hex(line, cap, at, site.heap_window_base);
    } else {
        append(line, cap, at, "-");
    }
    append(line, cap, at, " va=");
    append_decimal(line, cap, at, static_cast<unsigned long>(site.virtual_size >> 20));
    append(line, cap, at, " vahole=");
    append_decimal(line, cap, at, static_cast<unsigned long>(site.largest_hole >> 20));
    append(line, cap, at, " regs");
    for (std::size_t number = 0; number < std::size(site.registers); ++number) {
        append(line, cap, at, " x");
        append_decimal(line, cap, at, number);
        append(line, cap, at, "=0x");
        append_hex(line, cap, at, site.registers[number]);
    }
    append(line, cap, at, " sp=0x");
    append_hex(line, cap, at, site.sp);
    append_stack(line, cap, at, site);
    append(line, cap, at, "\n");
    static_cast<void>(::write(fd, line, at));
}

// --- The fault-history line ------------------------------------------------------------------------------------------

namespace {

std::atomic<bool> history_on{false};

/// What the process did with one library's file, or with its APKs (file_use).
struct FileUseSlot {
    std::atomic<std::uint64_t> opens{0};
    std::atomic<std::uint64_t> reads{0};
    std::atomic<std::uint64_t> bytes{0};
    std::atomic<std::uint64_t> maps{0};
};
FileUseSlot module_use[max_modules];
FileUseSlot apk_use;

FileUseSlot *use_slot(FileClass file, std::uint16_t module) {
    if (file == FileClass::apk) return &apk_use;
    if (file == FileClass::lib && module >= 1 && module <= max_modules) return &module_use[module - 1];
    return nullptr;
}

/// The registered module named `name`, its index + 1, or 0.
std::uint16_t module_named(string_view name) {
    const std::size_t count = registered_count.load(std::memory_order_acquire);
    for (std::size_t index = 0; index < count; ++index) {
        const RegisteredModule &module = registered_modules[index];
        if (string_view(module.soname, module.soname_size) == name) return static_cast<std::uint16_t>(index + 1);
    }
    return 0;
}

/// The registered module that holds `address`, its index + 1, or 0.
std::uint16_t module_at(std::uint64_t address) {
    const std::size_t count = registered_count.load(std::memory_order_acquire);
    for (std::size_t index = 0; index < count; ++index) {
        const RegisteredModule &module = registered_modules[index];
        if (address >= module.image_begin && address < module.image_end) return static_cast<std::uint16_t>(index + 1);
    }
    return 0;
}

/// `rest` (a path below "/proc/") masked into `entry`, as PathClass says.
void mask_entry(string_view rest, char (&entry)[19]) {
    std::size_t at = 0;
    for (std::size_t index = 0; index < rest.size() && at + 1 < sizeof entry; ++index) {
        const char byte = rest[index];
        if (byte >= '0' && byte <= '9') {
            entry[at++] = 'N';
            while (index + 1 < rest.size() && rest[index + 1] >= '0' && rest[index + 1] <= '9') ++index;
            continue;
        }
        const bool kept = (byte >= 'a' && byte <= 'z') || byte == '_' || byte == '.' || byte == '-' || byte == '/';
        entry[at++] = kept ? byte : '?';
    }
    entry[at] = '\0';
}

bool below(string_view path, string_view folder) {
    return path == folder || (starts_with(path, folder) && path.size() > folder.size() && path[folder.size()] == '/');
}

// Android's own paths (crash_report.h known_paths). Append only: a history line's "/k<n>" is entry n of this list.
constexpr KnownPath known_path_list[] = {
    {"/dev/urandom"},
    {"/dev/random"},
    {"/dev/zero"},
    {"/dev/null"},
    {"/dev/ashmem"},
    {"/dev/__properties__/property_info"},
    {"/dev/__properties__/properties_serial"},
    {"/dev/__properties__/u:object_r:bootloader_prop:s0"},
    {"/dev/__properties__/u:object_r:build_prop:s0"},
    {"/dev/__properties__/u:object_r:dalvik_config_prop:s0"},
    {"/dev/__properties__/u:object_r:default_prop:s0"},
    {"/dev/__properties__/u:object_r:exported_default_prop:s0"},
    {"/dev/__properties__/u:object_r:fingerprint_prop:s0"},
    {"/dev/__properties__/u:object_r:graphics_config_prop:s0"},
    {"/dev/__properties__/u:object_r:soc_prop:s0"},
    {"/dev/__properties__/u:object_r:surfaceflinger_prop:s0"},
    {"/dev/__properties__/u:object_r:system_prop:s0"},
    {"/dev/__properties__/u:object_r:timezone_prop:s0"},
    {"/dev/__properties__/u:object_r:use_memfd_prop:s0"},
    {"/dev/__properties__/u:object_r:userdebug_or_eng_prop:s0"},
    {"/dev/__properties__/u:object_r:vendor_default_prop:s0"},
    {"/dev/__properties__", true},
    {"/dev/binder"},
    {"/dev/hwbinder"},
    {"/dev/vndbinder"},
    {"/dev/kgsl-3d0"},
    {"/dev/mali0"},
    {"/dev/dri", true},
    {"/dev/ion"},
    {"/dev/dma_heap", true},
    {"/dev/input", true},
    {"/dev/cpuctl", true},
    {"/dev/cpuset", true},
    {"/dev/socket", true},
    {"/sys/devices/system/cpu/possible"},
    {"/sys/devices/system/cpu/present"},
    {"/sys/devices/system/cpu/online"},
    {"/sys/devices/system/cpu/kernel_max"},
    {"/sys/devices/system/cpu/*/cpufreq", true},
    {"/sys/devices/system/cpu/*/topology", true},
    {"/sys/devices/system/cpu/*/regs", true},
    {"/sys/devices/system/cpu/cpufreq", true},
    {"/sys/devices/system/cpu", true},
    {"/sys/devices/soc0", true},
    {"/sys/class/kgsl", true},
    {"/sys/class/thermal", true},
    {"/sys/class/power_supply", true},
    {"/sys/fs/cgroup", true},
    {"/sys/kernel", true},
    {"/system/build.prop"},
    {"/vendor/build.prop"},
    {"/system/lib64", true},
    {"/system/fonts", true},
    {"/system/etc", true},
    {"/system/usr/share/zoneinfo", true},
    {"/system/framework", true},
    {"/system/bin", true},
    {"/system", true},
    {"/system_ext", true},
    {"/vendor/lib64", true},
    {"/vendor/etc", true},
    {"/vendor", true},
    {"/product", true},
    {"/odm", true},
    {"/apex/com.android.tzdata", true},
    {"/apex/com.android.i18n", true},
    {"/apex/com.android.runtime", true},
    {"/apex/com.android.art", true},
    {"/apex", true},
    {"/data/local/tmp", true},
    {"/data/user/0/*/files", true},
    {"/data/user/0/*/cache", true},
    {"/data/user/0/*/code_cache", true},
    {"/data/user/0/*/no_backup", true},
    {"/data/user/0/*/shared_prefs", true},
    {"/data/user/0/*/databases", true},
    {"/data/user/0/*/lib", true},
    {"/data/user/0/*", true},
    {"/data/data/*/files", true},
    {"/data/data/*/cache", true},
    {"/data/data/*/code_cache", true},
    {"/data/data/*/no_backup", true},
    {"/data/data/*/shared_prefs", true},
    {"/data/data/*/databases", true},
    {"/data/data/*/lib", true},
    {"/data/data/*", true},
    {"/data/user_de/0/*", true},
    {"/storage/emulated/0/Android/data/*/files", true},
    {"/storage/emulated/0/Android/data/*/cache", true},
    {"/storage/emulated/0/Android/data/*", true},
    {"/storage/emulated/0/Android/obb/*", true},
    {"/storage/emulated/0/Android", true},
    {"/storage/emulated/0", true},
    {"/storage", true},
    {"/sdcard/Android/data/*", true},
    {"/sdcard/Android/obb/*", true},
    {"/sdcard", true},
    {"/data/app/*/*/lib/arm64", true},
    {"/data/app/*/*/oat", true},
    {"/data/app/*/*", true},
    {"/data/app", true},
    {"/data/dalvik-cache", true},
    {"/data/misc", true},
    {"/data/system", true},
    {"/data", true},
    {"/mnt", true},
    {"/cache", true},
    {"/linkerconfig", true},
};
static_assert(std::size(known_path_list) <= 255, "a history slot keeps a known path's number in one byte");

/// The next component of `rest` (the text up to the next '/', empty components skipped) in `part`; false at the end.
bool next_component(string_view &rest, string_view &part) {
    while (!rest.empty() && rest.front() == '/') rest.remove_prefix(1);
    if (rest.empty()) return false;
    const std::size_t end = rest.find('/');
    part = rest.substr(0, end);
    rest = end == string_view::npos ? string_view() : rest.substr(end);
    return true;
}

/// How many components of `entry` `path` matches ("*" any one): all of them, and for an exact entry nothing more;
/// -1 for no match.
int known_match(const KnownPath &entry, string_view path) {
    string_view pattern = entry.path;
    string_view want;
    string_view have;
    int matched = 0;
    while (next_component(pattern, want)) {
        if (!next_component(path, have) || (want != "*" && want != have)) return -1;
        ++matched;
    }
    if (!entry.prefix && next_component(path, have)) return -1;
    return matched;
}

/// The number (index + 1) of the known_path_list entry `path` matches with the most components, an exact one before
/// a prefix one, the first of equals; 0 for none.
std::uint8_t known_path_number(string_view path) {
    int best = -1;
    bool best_exact = false;
    std::uint8_t number = 0;
    for (std::size_t index = 0; index < std::size(known_path_list); ++index) {
        const KnownPath &entry = known_path_list[index];
        const int matched = known_match(entry, path);
        if (matched < 0) continue;
        if (matched > best || (matched == best && !entry.prefix && !best_exact)) {
            best = matched;
            best_exact = !entry.prefix;
            number = static_cast<std::uint8_t>(index + 1);
        }
    }
    return number;
}

const char *file_class_name(FileClass file) {
    switch (file) {
        case FileClass::proc: return "proc";
        case FileClass::sys: return "sys";
        case FileClass::dev: return "dev";
        case FileClass::lib: return "lib";
        case FileClass::apk: return "apk";
        case FileClass::code: return "code";
        case FileClass::data: return "data";
        case FileClass::other: return "other";
        case FileClass::relative: return "rel";
        case FileClass::none: break;
    }
    return "";
}

/// " <label> open <n> read <calls>/<bytes> map <n>".
void append_use(char *out, std::size_t cap, std::size_t &at, const char *label, const FileUseCounts &counts) {
    append(out, cap, at, label);
    append(out, cap, at, " open ");
    append_decimal(out, cap, at, static_cast<unsigned long>(counts.opens));
    append(out, cap, at, " read ");
    append_decimal(out, cap, at, static_cast<unsigned long>(counts.reads));
    append(out, cap, at, "/");
    append_decimal(out, cap, at, static_cast<unsigned long>(counts.bytes));
    append(out, cap, at, " map ");
    append_decimal(out, cap, at, static_cast<unsigned long>(counts.maps));
}

/// "lib-fault" for the faulting library's module (index + 1), "lib-<role>" for another, "lib-?" for none.
void append_module(char *out, std::size_t cap, std::size_t &at, std::uint16_t module, std::uint16_t faulting) {
    const std::size_t count = registered_count.load(std::memory_order_acquire);
    append(out, cap, at, "lib-");
    if (module == faulting) {
        append(out, cap, at, "fault");
    } else if (module >= 1 && module <= count) {
        const RegisteredModule &entry = registered_modules[module - 1];
        append(out, cap, at, library_role(string_view(entry.soname, entry.soname_size)));
    } else {
        append(out, cap, at, "?");
    }
}

const char *form_name(LibraryForm form) {
    switch (form) {
        case LibraryForm::bare: return "bare";
        case LibraryForm::system: return "system";
        case LibraryForm::apex: return "apex";
        case LibraryForm::app: return "app";
        case LibraryForm::apk: return "apk";
        case LibraryForm::other: return "other";
        case LibraryForm::none: break;
    }
    return "none";
}

constexpr std::uint16_t process_vm_readv_number = 270;  // Linux arm64's

/// "vm-self/<target>[/x<n>]" or "vm-other" for a process_vm_readv (crash_report.h).
void append_memory(char *out, std::size_t cap, std::size_t &at, const CallDetail &detail, std::uint16_t faulting) {
    if (!detail.remote_self) {
        append(out, cap, at, "vm-other");
        return;
    }
    append(out, cap, at, "vm-self/");
    switch (detail.target.kind) {
        case MemoryClass::lib:
            append_module(out, cap, at, detail.target.module, faulting);
            append(out, cap, at, "+0x");
            append_hex(out, cap, at, detail.target.offset);
            break;
        case MemoryClass::stack: append(out, cap, at, "stack"); break;
        case MemoryClass::mapped: append(out, cap, at, "mapped"); break;
        case MemoryClass::unmapped: append(out, cap, at, "unmapped"); break;
        case MemoryClass::none: append(out, cap, at, "-"); break;
    }
    if (detail.remote_ranges > 1) {
        append(out, cap, at, "/x");
        append_decimal(out, cap, at, detail.remote_ranges);
    }
}

/// "stderr/log/<tag>/f<n>", "stderr/fatal/f<n>" or "stderr/raw" for a write to fd 2 (crash_report.h), the tag one
/// of bionic's, "proc" for the program's name or "tag?".
void append_stderr(char *out, std::size_t cap, std::size_t &at, const StderrWrite &write) {
    constexpr std::size_t formats = sizeof bionic_log_formats / sizeof bionic_log_formats[0];
    append(out, cap, at, "stderr/");
    if (write.shape == StderrShape::raw) {
        append(out, cap, at, "raw");
        return;
    }
    if (write.shape == StderrShape::log) {
        append(out, cap, at, "log/");
        if (write.tag >= 1 && write.tag <= formats && bionic_log_formats[write.tag - 1].tag != nullptr) {
            append(out, cap, at, bionic_log_formats[write.tag - 1].tag);
        } else if (write.tag == tag_program) {
            append(out, cap, at, "proc");
        } else {
            append(out, cap, at, "tag?");
        }
    } else {
        append(out, cap, at, "fatal");
    }
    append(out, cap, at, "/f");
    if (write.format >= 1 && write.format <= formats) {
        append_decimal(out, cap, at, write.format);
    } else {
        append(out, cap, at, "?");
    }
}

/// " <number>[@<class>]=<result>[*<calls>]" for one slot shown with `calls` of its calls; `faulting` is the faulting
/// library's module (index + 1).
void append_event(char *out, std::size_t cap, std::size_t &at, const SyscallEvent &event, std::uint64_t calls,
                  std::uint16_t faulting) {
    append(out, cap, at, " ");
    append_decimal(out, cap, at, event.number);
    if (event.detail.stderr_write.shape != StderrShape::none) {
        append(out, cap, at, "@");
        append_stderr(out, cap, at, event.detail.stderr_write);
    } else if (event.number == process_vm_readv_number) {
        append(out, cap, at, "@");
        append_memory(out, cap, at, event.detail, faulting);
    } else if (event.file != FileClass::none) {
        append(out, cap, at, "@");
        if (event.file == FileClass::lib) {
            append_module(out, cap, at, event.module, faulting);
            if (event.form != LibraryForm::none) {  // a path: its form and whether it is the name the guest sees
                append(out, cap, at, "/");
                append(out, cap, at, form_name(event.form));
                append(out, cap, at, event.shown ? "/shown" : "/shown-");
                if (!event.shown) append(out, cap, at, form_name(event.shown_form));
            }
        } else {
            append(out, cap, at, file_class_name(event.file));
            if (event.file == FileClass::proc && event.entry[0] != '\0') {
                append(out, cap, at, "/");
                append(out, cap, at, string_view(event.entry, ::strnlen(event.entry, sizeof event.entry)));
            }
            if (event.known != 0) {
                append(out, cap, at, "/k");
                append_decimal(out, cap, at, event.known);
            }
        }
    }
    append(out, cap, at, "=");
    if (event.result < 0 && event.result >= -4095) {
        append(out, cap, at, "e");
        append_decimal(out, cap, at, static_cast<unsigned long>(-event.result));
    } else if (event.result >= 0 && event.result <= 65535) {
        append_decimal(out, cap, at, static_cast<unsigned long>(event.result));
    } else {
        append(out, cap, at, "0x");
        append_hex(out, cap, at, static_cast<std::uint64_t>(event.result));
    }
    if (calls > 1) {
        append(out, cap, at, "*");
        append_decimal(out, cap, at, static_cast<unsigned long>(calls));
    }
}

/// The calls of `event` up to the thread's call `upto` (none when it began after it).
std::uint64_t calls_upto(const SyscallEvent &event, std::uint64_t upto) {
    if (event.first == 0 || event.first > upto) return 0;
    const std::uint64_t before = upto - event.first + 1;
    return event.calls < before ? event.calls : before;
}

/// Whether a call adds to the slot `event` instead of taking its own: the same number, result and class, and no
/// detail a slot of its own shows (a memory read's target, a write to stderr).
bool same_call(const SyscallEvent &event, std::uint64_t number, std::int64_t result, const PathClass &file,
               const CallDetail &detail) {
    if (number == process_vm_readv_number || detail.stderr_write.shape != StderrShape::none) return false;
    if (event.number == process_vm_readv_number || event.detail.stderr_write.shape != StderrShape::none) return false;
    return event.number == number && event.result == result && event.file == file.file &&
           event.module == file.module && std::memcmp(event.entry, file.entry, sizeof event.entry) == 0 &&
           event.form == file.form && event.shown_form == file.shown_form && event.shown == file.shown &&
           event.known == file.known;
}

}  // namespace

LibraryForm library_form(string_view path) {
    if (path.empty()) return LibraryForm::none;
    if (path.find('/') == string_view::npos) return LibraryForm::bare;
    if (path.find(".apk!/") != string_view::npos) return LibraryForm::apk;
    if (below(path, "/data/app")) {
        return path.find("/lib/arm64/") != string_view::npos ? LibraryForm::app : LibraryForm::other;
    }
    for (const string_view folder : {"/system", "/system_ext", "/vendor", "/product", "/odm"}) {
        if (below(path, folder)) return LibraryForm::system;
    }
    if (below(path, "/apex")) return LibraryForm::apex;
    return LibraryForm::other;
}

void name_module(std::uint64_t bias, string_view shown) {
    const std::size_t count = registered_count.load(std::memory_order_acquire);
    for (std::size_t index = 0; index < count; ++index) {
        RegisteredModule &module = registered_modules[index];
        if (module.bias != bias) continue;
        module.shown_form.store(library_form(shown), std::memory_order_relaxed);
        module.shown_hash.store(text_hash(shown), std::memory_order_relaxed);
        return;
    }
}

PathClass classify_path(string_view path) {
    PathClass result;
    if (path.size() > 4096) path = path.substr(0, 4096);
    if (path.empty()) return result;
    if (below(path, "/proc")) {
        result.file = FileClass::proc;
        mask_entry(path.size() > 6 ? path.substr(6) : string_view(), result.entry);
        return result;
    }
    if (below(path, "/sys")) {
        result.file = FileClass::sys;
        result.known = known_path_number(path);
        return result;
    }
    if (below(path, "/dev")) {
        result.file = FileClass::dev;
        result.known = known_path_number(path);
        return result;
    }
    const string_view name = path.substr(path.rfind('/') + 1);  // npos + 1 is 0: the whole path
    if (!name.empty()) {
        if (const std::uint16_t module = module_named(name); module != 0) {
            result.file = FileClass::lib;
            result.module = module;
            const RegisteredModule &entry = registered_modules[module - 1];
            result.form = library_form(path);
            result.shown_form = entry.shown_form.load(std::memory_order_relaxed);
            const std::uint64_t shown = entry.shown_hash.load(std::memory_order_relaxed);
            result.shown = shown != 0 && shown == text_hash(path);
            return result;
        }
        if (name.size() > 4 && name.substr(name.size() - 4) == ".apk") {
            result.file = FileClass::apk;
            return result;
        }
    }
    if (path.front() != '/') {
        result.file = FileClass::relative;
    } else if (below(path, "/data/app")) {
        result.file = FileClass::code;
    } else if (below(path, "/data/data") || below(path, "/data/user") || below(path, "/data/user_de") ||
               below(path, "/storage") || below(path, "/sdcard")) {
        result.file = FileClass::data;
    } else {
        result.file = FileClass::other;
    }
    if (result.file != FileClass::relative) result.known = known_path_number(path);
    return result;
}

std::span<const KnownPath> known_paths() { return known_path_list; }

void record_syscall(SyscallHistory &history, std::uint64_t number, std::int64_t result, const PathClass &file,
                    const CallDetail &detail) {
    if (number >= first_runtime_syscall) return;  // the runtime's own (crash_report.h)
    if (history.in_handler) {
        // A call of the handler that has the thread's fault: counted, and the ring keeps the calls before the fault.
        history.handler_calls = history.handler_calls + 1;
        return;
    }
    const std::uint64_t call = history.count + 1;
    if (history.slots != 0) {
        // The same call as the newest slot's: one more of it. The handler reads the slot's calls up to the count, so
        // a fault between the two stores shows the slot as it was.
        SyscallEvent &newest = history.events[(history.slots - 1) % history_size];
        if (newest.calls < UINT32_MAX && same_call(newest, number, result, file, detail)) {
            newest.calls = newest.calls + 1;
            std::atomic_signal_fence(std::memory_order_release);
            history.count = call;
            return;
        }
    }
    SyscallEvent &event = history.events[history.slots % history_size];
    event.result = result;
    event.first = call;
    event.calls = 1;
    event.number = static_cast<std::uint16_t>(number);  // Linux arm64's numbers are below 2^16
    event.module = file.module;
    event.file = file.file;
    std::memcpy(event.entry, file.entry, sizeof event.entry);
    event.form = file.form;
    event.shown_form = file.shown_form;
    event.shown = file.shown;
    event.known = file.known;
    event.detail = detail;
    // The thread's own signal handler reads the ring: the event is complete before the counts show it.
    std::atomic_signal_fence(std::memory_order_release);
    history.slots = history.slots + 1;
    history.count = call;
}

bool history_enabled() { return history_on.load(std::memory_order_relaxed); }

void enable_history(bool enabled) { history_on.store(enabled, std::memory_order_relaxed); }

void note_file_use(FileClass file, std::uint16_t module, FileUse use, std::uint64_t bytes) {
    FileUseSlot *slot = use_slot(file, module);
    if (slot == nullptr) return;
    switch (use) {
        case FileUse::open: slot->opens.fetch_add(1, std::memory_order_relaxed); break;
        case FileUse::read:
            slot->reads.fetch_add(1, std::memory_order_relaxed);
            slot->bytes.fetch_add(bytes, std::memory_order_relaxed);
            break;
        case FileUse::map: slot->maps.fetch_add(1, std::memory_order_relaxed); break;
    }
}

FileUseCounts file_use(FileClass file, std::uint16_t module) {
    const FileUseSlot *slot = use_slot(file, module);
    if (slot == nullptr) return {};
    return {.opens = slot->opens.load(std::memory_order_relaxed),
            .reads = slot->reads.load(std::memory_order_relaxed),
            .bytes = slot->bytes.load(std::memory_order_relaxed),
            .maps = slot->maps.load(std::memory_order_relaxed)};
}

void reset_file_use() {
    for (FileUseSlot *slot = module_use; slot != module_use + max_modules; ++slot) {
        slot->opens.store(0, std::memory_order_relaxed);
        slot->reads.store(0, std::memory_order_relaxed);
        slot->bytes.store(0, std::memory_order_relaxed);
        slot->maps.store(0, std::memory_order_relaxed);
    }
    apk_use.opens.store(0, std::memory_order_relaxed);
    apk_use.reads.store(0, std::memory_order_relaxed);
    apk_use.bytes.store(0, std::memory_order_relaxed);
    apk_use.maps.store(0, std::memory_order_relaxed);
}

namespace {

std::atomic<const apkrt_loader *> walk_loader{nullptr};

/// " phdr-walk <calls>" and, after a call, where the latest is and its object (crash_report.h): now, or as `held` has
/// them (the fault the thread's own handler had), with the loader's object list as it is now.
void append_walk(char *out, std::size_t cap, std::size_t &at, std::uint16_t faulting, const HandOver *held) {
    const apkrt_loader *const loader = walk_loader.load(std::memory_order_acquire);
    if (loader == nullptr) return;
    const std::uint64_t calls =
        held != nullptr ? held->walk_calls : __atomic_load_n(&loader->walk_calls, __ATOMIC_RELAXED);
    append(out, cap, at, " phdr-walk ");
    append_decimal(out, cap, at, static_cast<unsigned long>(calls));
    if (calls == 0) return;
    const std::uint32_t state =
        held != nullptr ? held->walk_state : __atomic_load_n(&loader->walk_state, __ATOMIC_RELAXED);
    const std::uint32_t index = held != nullptr ? held->walk_at : __atomic_load_n(&loader->walk_at, __ATOMIC_RELAXED);
    const std::uint32_t count =
        held != nullptr ? held->walk_count : __atomic_load_n(&loader->walk_count, __ATOMIC_RELAXED);
    append(out, cap, at, state == APKRT_WALK_ALL ? " all " : state == APKRT_WALK_STOPPED ? " stopped " : " in ");
    append_decimal(out, cap, at, index);
    append(out, cap, at, "/");
    append_decimal(out, cap, at, count);
    if (index == 0 || index > count || loader->objects == nullptr) return;
    const auto address = reinterpret_cast<std::uint64_t>(loader->objects[index - 1].phdr);
    const Module module = resolve_registered(address, nullptr);
    if (!module.found) {
        append(out, cap, at, " -");
        return;
    }
    append(out, cap, at, " ");
    if (kept_soname(module.soname)) {
        append(out, cap, at, module.soname);
    } else {
        append(out, cap, at, "app library ");
        append_decimal(out, cap, at, static_cast<unsigned long>(module.app_index));
    }
    if (module_at(address) == faulting) append(out, cap, at, " fault");
}

}  // namespace

void note_loader(const apkrt_loader *loader) {
    walk_loader.store(loader, std::memory_order_release);
}

HandOver hand_over_state(std::uint64_t pc, std::uint64_t upto) {
    HandOver over;
    over.pc = pc;
    over.upto = upto;
    if (const apkrt_loader *const loader = walk_loader.load(std::memory_order_acquire); loader != nullptr) {
        over.walk_calls = __atomic_load_n(&loader->walk_calls, __ATOMIC_RELAXED);
        over.walk_state = __atomic_load_n(&loader->walk_state, __ATOMIC_RELAXED);
        over.walk_at = __atomic_load_n(&loader->walk_at, __ATOMIC_RELAXED);
        over.walk_count = __atomic_load_n(&loader->walk_count, __ATOMIC_RELAXED);
    }
    over.lib = file_use(FileClass::lib, module_at(pc));
    over.apk = file_use(FileClass::apk, 0);
    return over;
}

void write_fault_history_line(int fd, const FaultHistory &fault) {
    const std::uint16_t faulting = module_at(fault.pc);
    if (faulting == 0) return;
    const RegisteredModule &module = registered_modules[faulting - 1];
    // The recent slots fill what the head leaves, the newest kept (on the thread's 64 KiB host signal stack).
    char line[8192];
    std::size_t at = 0;
    constexpr std::size_t cap = sizeof line;
    append(line, cap, at, "E/apkrt: fault-history lib ");
    append(line, cap, at, library_role(string_view(module.soname, module.soname_size)));
    append(line, cap, at, " sites ");
    if (!fault.sites_known) {
        append(line, cap, at, "-");
    } else {
        append(line, cap, at, "x18 ");
        append_decimal(line, cap, at, fault.x18_islands);
        append(line, cap, at, " tp ");
        append_decimal(line, cap, at, fault.thread_pointer_reads);
        append(line, cap, at, "/");
        append_decimal(line, cap, at, fault.thread_pointer_writes);
        append(line, cap, at, " svc ");
        append_decimal(line, cap, at, fault.syscalls);
        append(line, cap, at, " hooks ");
        append_decimal(line, cap, at, fault.entry_hooks);
        append(line, cap, at, " branch-words ");
        if (fault.branch_words < 0) {
            append(line, cap, at, "unknown");
        } else {
            append_decimal(line, cap, at, static_cast<unsigned long>(fault.branch_words));
        }
    }
    // The fault the thread's own handler had: the counts as they were when it went there (crash_report.h HandOver).
    const HandOver *held = nullptr;
    if (fault.history != nullptr) {
        const HandOver &over = fault.history->hand_over;
        const std::uint64_t count = fault.history->count;
        if (over.pc != 0 && over.pc == fault.pc && over.upto == (fault.upto < count ? fault.upto : count)) held = &over;
    }
    append_walk(line, cap, at, faulting, held);
    append_use(line, cap, at, " lib-file", held != nullptr ? held->lib : file_use(FileClass::lib, faulting));
    append_use(line, cap, at, " apk", held != nullptr ? held->apk : file_use(FileClass::apk, 0));
    append(line, cap, at, " recent ");
    if (fault.history == nullptr) {
        append(line, cap, at, "-");
    } else {
        const SyscallHistory &history = *fault.history;
        const std::uint64_t count = history.count;
        const std::uint64_t upto = fault.upto < count ? fault.upto : count;
        const std::uint64_t after = count - upto;
        // The newest history_size - 1 slots (the oldest may be the one the thread is writing anew), without the
        // ones that began after `upto`.
        const std::uint64_t slots = history.slots;
        const std::uint64_t oldest = slots > history_size - 1 ? slots - (history_size - 1) : 0;
        std::uint64_t end = slots;
        while (end > oldest && calls_upto(history.events[(end - 1) % history_size], upto) == 0) --end;
        // From the newest back, as many slots as the line holds; the rest of the head and the newline take at most
        // 96 bytes.
        std::size_t room = cap - at > 96 ? cap - at - 96 : 0;
        std::uint64_t begin = end;
        std::uint64_t shown = 0;
        while (begin > oldest) {
            const SyscallEvent &event = history.events[(begin - 1) % history_size];
            const std::uint64_t calls = calls_upto(event, upto);
            char text[160];
            std::size_t length = 0;
            append_event(text, sizeof text, length, event, calls, faulting);
            if (length > room) break;
            room -= length;
            shown += calls;
            --begin;
        }
        append_decimal(line, cap, at, static_cast<unsigned long>(shown));
        append(line, cap, at, "/");
        append_decimal(line, cap, at, static_cast<unsigned long>(upto));
        if (after != 0) {
            append(line, cap, at, " after ");
            append_decimal(line, cap, at, static_cast<unsigned long>(after));
        }
        if (held != nullptr) {
            append(line, cap, at, " handler ");
            append_decimal(line, cap, at, static_cast<unsigned long>(history.handler_calls));
        }
        append(line, cap, at, ":");
        for (std::uint64_t slot = begin; slot < end; ++slot) {
            const SyscallEvent &event = history.events[slot % history_size];
            append_event(line, cap, at, event, calls_upto(event, upto), faulting);
        }
    }
    append(line, cap, at, "\n");
    static_cast<void>(::write(fd, line, at));
}

void write_fault_back_line(int fd, const FaultBack &back) {
    char line[160];
    constexpr std::size_t cap = sizeof line;
    std::size_t at = 0;
    const auto signed_decimal = [&](std::int64_t value) {
        if (value < 0) append(line, cap, at, "-");
        const auto magnitude =
            value < 0 ? static_cast<std::uint64_t>(-(value + 1)) + 1 : static_cast<std::uint64_t>(value);
        append_decimal(line, cap, at, static_cast<unsigned long>(magnitude));
    };
    append(line, cap, at, "E/apkrt: fault-back ");
    append_decimal(line, cap, at, back.number);
    append(line, cap, at, " sig ");
    signed_decimal(back.signal);
    append(line, cap, at, " code ");
    signed_decimal(back.code);
    switch (back.how) {
        case FaultBackHow::returned:
            if (back.value == 0) {
                append(line, cap, at, " returned pc same");
            } else if (back.value > -(std::int64_t{1} << 20) && back.value < (std::int64_t{1} << 20)) {
                append(line, cap, at, back.value > 0 ? " returned pc +" : " returned pc ");
                signed_decimal(back.value);
            } else {
                append(line, cap, at, " returned pc far");
            }
            break;
        case FaultBackHow::left: append(line, cap, at, " left"); break;
        case FaultBackHow::refault:
            append(line, cap, at, " refault ");
            signed_decimal(back.value);
            break;
        case FaultBackHow::faulted_in_handler:
            append(line, cap, at, " faulted-in-handler sig ");
            signed_decimal(back.value);
            break;
        case FaultBackHow::exit_thread:
            append(line, cap, at, " exit-thread ");
            signed_decimal(back.value);
            break;
        case FaultBackHow::exit:
            append(line, cap, at, " exit ");
            signed_decimal(back.value);
            break;
        case FaultBackHow::died_in_handler:
        case FaultBackHow::died_after_return:
            append(line, cap, at, " died sig ");
            signed_decimal(back.value);
            append(line, cap, at, back.how == FaultBackHow::died_in_handler ? " in-handler" : " after-return");
            break;
    }
    append(line, cap, at, " syscalls ");
    append_decimal(line, cap, at, back.syscalls);
    append(line, cap, at, "\n");
    static_cast<void>(::write(fd, line, at));
}

namespace {

std::atomic<std::uint64_t> abort_message_mapping{0};

// bionic's magic_abort_msg_t (libc/bionic/android_set_abort_message.cpp): two magic words, the mapping's size (the
// header's 24 bytes and the text with its terminator), then the text.
constexpr std::uint64_t abort_magic1 = 0xb18e40886ac388f0ULL;
constexpr std::uint64_t abort_magic2 = 0xc6dfba755a1de0b5ULL;
constexpr std::size_t abort_header = 24;
constexpr std::size_t masked_limit = 160;

/// Reads `size` bytes at `address` into `out` without faulting: false when any of them is not mapped.
bool read_guest(std::uint64_t address, void *out, std::size_t size) {
    vm_size_t read = 0;
    return ::vm_read_overwrite(::mach_task_self(), static_cast<vm_address_t>(address), size,
                               reinterpret_cast<vm_address_t>(out), &read) == KERN_SUCCESS &&
           read == size;
}

/// Appends `text` quoted and masked: printable ASCII only ('?' for any other byte, '\'' for '"'), a word that
/// starts with '/' as "<path>", at most masked_limit bytes of the text.
void append_masked(char *out, std::size_t cap, std::size_t &at, const char *text, std::size_t length) {
    append(out, cap, at, "\"");
    std::size_t written = 0;
    bool word_start = true;
    for (std::size_t index = 0; index < length && written < masked_limit; ++index) {
        const auto byte = static_cast<unsigned char>(text[index]);
        if (byte == '/' && word_start) {
            append(out, cap, at, "<path>");
            written += 6;
            while (index + 1 < length && text[index + 1] != ' ' && text[index + 1] != '\t') ++index;
            word_start = false;
            continue;
        }
        char shown[2] = {byte == '"' ? '\'' : byte >= 0x20 && byte < 0x7f ? static_cast<char>(byte) : '?', '\0'};
        append(out, cap, at, shown);
        ++written;
        word_start = byte == ' ' || byte == '\t' || byte == '=' || byte == ':' || byte == '(' || byte == '\'';
    }
    append(out, cap, at, "\"");
}

}  // namespace

void note_abort_message(std::uint64_t mapping) {
    std::uint64_t none = 0;
    abort_message_mapping.compare_exchange_strong(none, mapping);
}

void reset_abort_message() {
    abort_message_mapping.store(0);
}

void write_abort_site_line(int fd, const AbortSite &site) {
    char line[1024];
    std::size_t at = 0;
    constexpr std::size_t cap = sizeof line;
    append(line, cap, at, "E/apkrt: abort-site pc ");
    format_frame(line, cap, at, site.pc, resolve_registered(site.pc, nullptr));
    append(line, cap, at, " frames");
    char frames[512];
    std::size_t frames_at = 0;
    write_backtrace(frames, sizeof frames, frames_at, site.fp, 8, resolve_registered, nullptr);
    // write_backtrace's "#<n> <frame>\n" entries, on one line.
    for (std::size_t index = 0; index < frames_at; ++index) {
        if (frames[index] == '\n') continue;
        if (frames[index] == '#') append(line, cap, at, " ");
        const char shown[2] = {frames[index], '\0'};
        append(line, cap, at, shown);
    }
    if (frames_at == 0) append(line, cap, at, " -");
    append(line, cap, at, " message ");
    const std::uint64_t mapping = abort_message_mapping.load();
    std::uint64_t header[3] = {};
    char text[masked_limit * 2];
    std::size_t length = 0;
    if (mapping != 0 && read_guest(mapping, header, sizeof header) && header[0] == abort_magic1 &&
        header[1] == abort_magic2 && header[2] > abort_header) {
        // The text without its terminator, as far as one read of the bounded buffer gets.
        length = static_cast<std::size_t>(header[2]) - abort_header - 1;
        if (length > sizeof text) length = sizeof text;
        if (!read_guest(mapping + abort_header, text, length)) length = 0;
        for (std::size_t index = 0; index < length; ++index) {
            if (text[index] == '\0') {
                length = index;
                break;
            }
        }
    }
    if (length > 0) {
        append_masked(line, cap, at, text, length);
    } else {
        append(line, cap, at, "-");
    }
    append(line, cap, at, " output ");
    if (site.output != nullptr && site.output_length > 0) {
        append_masked(line, cap, at, site.output, site.output_length);
    } else {
        append(line, cap, at, "-");
    }
    append(line, cap, at, "\n");
    static_cast<void>(::write(fd, line, at));
}

namespace {

/// bionic's pthread_internal_t up to the end of its attr (libc/bionic/pthread_internal.h, pthread_attr_t of
/// libc/include/bits/pthread_types.h): what the fault path reads of the faulting thread.
struct BionicThreadHead {
    std::uint64_t next;
    std::uint64_t prev;
    std::int32_t tid;
    std::uint32_t cached_pid;  // cached_pid_ : 31, vforked_ : 1
    std::uint32_t attr_flags;
    std::uint32_t attr_padding;
    std::uint64_t stack_base;  // the thread mapping's start: its guard_size bytes are the guard
    std::uint64_t stack_size;  // up to the thread's static TLS
    std::uint64_t guard_size;
};
static_assert(offsetof(BionicThreadHead, stack_base) == 32 && offsetof(BionicThreadHead, guard_size) == 48);

constexpr std::uint64_t tls_slot_thread_id = 1;  // bionic's TLS_SLOT_THREAD_ID on arm64 (platform/bionic/tls_defines.h)

}  // namespace

bool guest_thread_stack(std::uint64_t thread_pointer, std::uint64_t &base, std::uint64_t &size, std::uint64_t &guard) {
    base = size = guard = 0;
    std::uint64_t thread = 0;
    BionicThreadHead head{};
    if (thread_pointer == 0 ||
        !read_guest(thread_pointer + tls_slot_thread_id * sizeof(std::uint64_t), &thread, sizeof thread) ||
        thread == 0 || !read_guest(thread, &head, sizeof head) || head.stack_base == 0 ||
        head.stack_size <= head.guard_size) {
        return false;
    }
    base = head.stack_base;
    size = head.stack_size;
    guard = head.guard_size;
    return true;
}


// --- What a call adds to its class in the ring: process_vm_readv's target, stderr's shape ---------------------------

MemoryTarget classify_address(std::uint64_t address, std::uint64_t thread_pointer) {
    MemoryTarget target;
    if (const std::uint16_t module = module_at(address); module != 0) {
        target.kind = MemoryClass::lib;
        target.module = module;
        target.offset = address - registered_modules[module - 1].bias;
        return target;
    }
    std::uint64_t low = 0, high = 0, guard = 0;
    main_stack(low, high, guard);
    std::uint64_t base = 0, size = 0, thread_guard = 0;
    if ((high > low && address + guard >= low && address < high) ||
        (guest_thread_stack(thread_pointer, base, size, thread_guard) && address >= base && address - base < size)) {
        target.kind = MemoryClass::stack;
        return target;
    }
    vm_address_t region = static_cast<vm_address_t>(address);
    vm_size_t region_size = 0;
    vm_region_basic_info_data_64_t info{};
    mach_msg_type_number_t info_count = VM_REGION_BASIC_INFO_COUNT_64;
    mach_port_t object = MACH_PORT_NULL;
    // vm_region_64 gives the region at or above the address: mapped only when it starts at or below it.
    const kern_return_t found = ::vm_region_64(::mach_task_self(), &region, &region_size, VM_REGION_BASIC_INFO_64,
                                               reinterpret_cast<vm_region_info_t>(&info), &info_count, &object);
    const bool mapped = found == KERN_SUCCESS && region <= address;
    target.kind = mapped ? MemoryClass::mapped : MemoryClass::unmapped;
    return target;
}

namespace {

constexpr std::size_t format_count = sizeof bionic_log_formats / sizeof bionic_log_formats[0];

/// The position after the conversion that starts at format[at] ('%' there): flags, width, precision, length
/// modifiers and the conversion's letter, as bionic's out_vformat reads them.
std::size_t past_conversion(string_view format, std::size_t at) {
    ++at;
    while (at < format.size() && string_view("-+ #0'").find(format[at]) != string_view::npos) ++at;
    while (at < format.size() && ((format[at] >= '0' && format[at] <= '9') || format[at] == '*')) ++at;
    if (at < format.size() && format[at] == '.') {
        ++at;
        while (at < format.size() && ((format[at] >= '0' && format[at] <= '9') || format[at] == '*')) ++at;
    }
    while (at < format.size() && string_view("hljztLq").find(format[at]) != string_view::npos) ++at;
    return at < format.size() ? at + 1 : at;
}

/// How many literal bytes of `format` `message` matches, its literal pieces in order (the first at the start, the last
/// at the end, a conversion matching anything, "%%" a '%'); 0 when it does not match.
std::size_t format_match(string_view format, string_view message) {
    char piece[512];
    std::size_t at = 0, from = 0, score = 0;
    bool first = true;
    for (;;) {
        std::size_t size = 0;
        while (at < format.size()) {
            if (format[at] == '%') {
                if (at + 1 >= format.size() || format[at + 1] != '%') break;
                ++at;  // "%%": its second '%' is the literal
            }
            if (size < sizeof piece) piece[size++] = format[at];
            ++at;
        }
        const string_view literal(piece, size);
        const bool last = at >= format.size();
        if (first && last) return message == literal ? size : 0;
        if (first) {
            if (!starts_with(message, literal)) return 0;
            from = size;
        } else if (last) {
            if (message.size() < from + size || message.substr(message.size() - size) != literal) return 0;
            return score + size;
        } else {
            const std::size_t found = message.find(literal, from);
            if (found == string_view::npos) return 0;
            from = found + size;
        }
        score += size;
        at = past_conversion(format, at);
        first = false;
    }
}

/// The number of the first bionic_log_formats.h entry with `tag` as its tag, 0 for none.
std::uint16_t tag_number(string_view tag) {
    for (std::size_t index = 0; index < format_count; ++index) {
        if (bionic_log_formats[index].tag != nullptr && tag == bionic_log_formats[index].tag) {
            return static_cast<std::uint16_t>(index + 1);
        }
    }
    return 0;
}

/// tag_number's number, or tag_program for the program's name, whole or after its last '/' (crash_report.h).
std::uint16_t tag_of(string_view tag, std::string (*program_name)()) {
    const std::uint16_t number = tag_number(tag);
    if (number != 0 || tag.empty() || program_name == nullptr) return number;
    const std::string name = program_name();
    const string_view program = name;
    if (program.empty()) return 0;
    const std::size_t slash = program.rfind('/');
    if (tag == program || (slash != string_view::npos && tag == program.substr(slash + 1))) return tag_program;
    return 0;
}

struct GuestIovec {
    std::uint64_t base = 0;
    std::uint64_t length = 0;
};

/// The guest's bytes of `piece` into `out` (fewer than `size`), false when they are too many or not mapped.
bool read_piece(const GuestIovec &piece, char *out, std::size_t size, string_view &text) {
    if (piece.length >= size) return false;
    if (piece.length != 0 && !read_guest(piece.base, out, static_cast<std::size_t>(piece.length))) return false;
    text = string_view(out, static_cast<std::size_t>(piece.length));
    return true;
}

}  // namespace

std::uint16_t bionic_format_of(StderrShape shape, string_view tag, string_view message) {
    std::size_t best_score = 0;
    std::uint16_t best = 0;
    for (std::size_t index = 0; index < format_count; ++index) {
        const BionicLogFormat &entry = bionic_log_formats[index];
        if (shape == StderrShape::fatal) {
            if (!entry.fatal) continue;
        } else if (shape == StderrShape::log) {
            // A fatal's log write carries its message with tag "libc" (async_safe_fatal_va_list).
            if (entry.fatal ? tag != "libc" : (entry.tag != nullptr && tag != entry.tag)) continue;
        } else {
            return 0;
        }
        const std::size_t score = format_match(entry.format, message);
        if (score > best_score) {
            best_score = score;
            best = static_cast<std::uint16_t>(index + 1);
        }
    }
    return best;
}

StderrWrite classify_stderr_write(bool vectored, std::uint64_t buffer, std::uint64_t count,
                                  std::string (*program_name)()) {
    StderrWrite write{.shape = StderrShape::raw};
    if (!vectored || (count != 2 && count != 4)) return write;
    GuestIovec pieces[4];
    if (!read_guest(buffer, pieces, static_cast<std::size_t>(count) * sizeof pieces[0])) return write;
    char tag_bytes[64], message_bytes[1024], separator_bytes[4], newline_bytes[4];  // bionic: at most 1023 bytes
    string_view tag, message, separator, newline;
    const std::size_t message_at = count == 4 ? 2 : 0;
    if (!read_piece(pieces[message_at], message_bytes, sizeof message_bytes, message) ||
        !read_piece(pieces[count - 1], newline_bytes, sizeof newline_bytes, newline) || newline != "\n") {
        return write;
    }
    if (count == 4) {
        if (!read_piece(pieces[1], separator_bytes, sizeof separator_bytes, separator) || separator != ": " ||
            !read_piece(pieces[0], tag_bytes, sizeof tag_bytes, tag)) {
            return write;
        }
        write.shape = StderrShape::log;
        write.tag = tag_of(tag, program_name);
    } else {
        write.shape = StderrShape::fatal;
    }
    write.format = bionic_format_of(write.shape, tag, message);
    return write;
}

namespace {
thread_local StderrWrite last_log_packet;
}  // namespace

void note_log_packet(string_view tag, string_view message, std::string (*program_name)()) {
    last_log_packet = {.shape = StderrShape::log, .tag = tag_of(tag, program_name),
                       .format = bionic_format_of(StderrShape::log, tag, message)};
}

StderrWrite take_log_packet() {
    const StderrWrite packet = last_log_packet;
    last_log_packet = {};
    return packet;
}

}  // namespace apkrt::crash
