// The files of /proc and /sys that the runtime writes (proc.h, ADR-0033 decision 8), and the property area
// (properties.h). Each open writes what Linux would show at that moment into an unlinked temporary file of
// the host and gives the guest that file, so that reads, seeks, fstat and mmap work as on any file. The
// formats are Linux 6.6's, the kernel of Android 15's emulator: fs/proc/array.c (stat, status), fs/proc/base.c
// (cmdline), fs/proc/task_mmu.c (maps), drivers/base/cpu.c (possible, online), arch/arm64/kernel/cpuinfo.c
// (cpuinfo), fs/proc/fd.c and the anonymous inodes (the links of fd/). /proc/self/map_files is fs/proc/base.c's too,
// a folder the runtime lists itself.
#include "proc.h"

#include "descriptors.h"
#include "dl.h"
#include "hwcap.h"
#include "identity.h"
#include "memfd.h"
#include "properties.h"
#include "signals.h"
#include "sockets.h"
#include "syscalls.h"
#include "threads.h"
#include "vfs.h"

#include <TargetConditionals.h>
#include <fcntl.h>
#include <mach/mach.h>
#if TARGET_OS_IPHONE
#include <os/proc.h>
#endif
#include <sys/mman.h>
#include <sys/param.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <charconv>
#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <format>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

namespace apkrt::proc {
namespace {

/// A file the guest mapped (map_file): its range, its guest path, the file offset at `begin`, and the device and
/// inode its container's stat gives, split in Linux's way.
struct FileMapping {
    std::uint64_t begin = 0, end = 0;
    std::string path;
    std::uint64_t offset = 0;
    std::uint32_t major = 0, minor = 0;
    std::uint64_t inode = 0;
    bool shared = false;    // MAP_SHARED
    bool writable = false;  // its descriptor was open for writing (FMODE_WRITE): its map_files link is 0600
};

struct State {
    std::mutex mutex;
    std::uint64_t stack_low = 0, stack_high = 0, stack_start = 0;
    std::uint64_t arguments_begin = 0, arguments_end = 0, environment_begin = 0, environment_end = 0;
    std::uint64_t start_ticks = 0;  // CLOCK_BOOTTIME at the start, in clock ticks
    bool has_main_thread = false;
    pthread_t main_thread{};
    std::string program;
    std::string executable;  // /proc/self/exe's target
    std::vector<FileMapping> files;  // in address order, apart from one another
};

/// The names in [begin, end) go; a mapping that reaches past either end keeps its rest, with its offset.
void forget(State &current, std::uint64_t begin, std::uint64_t end) {
    std::vector<FileMapping> kept;
    for (auto &mapping : current.files) {
        if (mapping.end <= begin || mapping.begin >= end) {
            kept.push_back(std::move(mapping));
            continue;
        }
        if (mapping.begin < begin) {
            auto left = mapping;
            left.end = begin;
            kept.push_back(std::move(left));
        }
        if (mapping.end > end) {
            auto right = mapping;
            right.offset += end - mapping.begin;
            right.begin = end;
            kept.push_back(std::move(right));
        }
    }
    current.files = std::move(kept);
}

void insert(State &current, FileMapping mapping) {
    const auto at = std::lower_bound(current.files.begin(), current.files.end(), mapping.begin,
                                     [](const FileMapping &a, std::uint64_t begin) { return a.begin < begin; });
    current.files.insert(at, std::move(mapping));
}

State &state() {
    static auto *instance = new State;  // as long as the process
    return *instance;
}

/// USER_HZ, the clock ticks of /proc: 100 on every Linux.
constexpr std::uint64_t ticks_per_second = 100;

std::uint64_t page_size() {
    return static_cast<std::uint64_t>(::getpagesize());
}

std::uint64_t page_down(std::uint64_t address) {
    return address & ~(page_size() - 1);
}

std::uint64_t page_up(std::uint64_t address) {
    return page_down(address + page_size() - 1);
}

/// The range of the strings `list` points to, a list ending in null: from the first to past the
/// last string's NUL; empty for an empty list.
std::pair<std::uint64_t, std::uint64_t> strings_range(const char *const *list) {
    std::size_t count = 0;
    while (list[count] != nullptr) ++count;
    if (count == 0) return {0, 0};
    const char *last = list[count - 1];
    return {reinterpret_cast<std::uint64_t>(list[0]), reinterpret_cast<std::uint64_t>(last + std::strlen(last) + 1)};
}

// --- Memory: /proc/meminfo and sysinfo ---------------------------------------------------------------------------

/// The memory the guest is told of, in bytes: the device's, what is free, and what the process may still use. On the
/// iPhone that is iOS's budget for the app (os_proc_available_memory), on the Mac the free and reclaimable pages.
/// free <= available <= total.
struct Memory {
    std::uint64_t total = 0, free = 0, available = 0;
};

Memory memory() {
    Memory memory;
    std::size_t length = sizeof memory.total;
    if (::sysctlbyname("hw.memsize", &memory.total, &length, nullptr, 0) != 0) memory.total = 0;
    vm_statistics64_data_t pages{};
    mach_msg_type_number_t count = HOST_VM_INFO64_COUNT;
    if (::host_statistics64(mach_host_self(), HOST_VM_INFO64, reinterpret_cast<host_info64_t>(&pages), &count) ==
        KERN_SUCCESS) {
        memory.free = std::uint64_t{pages.free_count} * vm_page_size;
        memory.available = memory.free + (std::uint64_t{pages.inactive_count} + pages.purgeable_count) * vm_page_size;
    }
#if TARGET_OS_IPHONE
    memory.available = ::os_proc_available_memory();
#endif
    memory.available = std::min(memory.available, memory.total);
    memory.free = std::min(memory.free, memory.available);
    return memory;
}

/// Android 15's /proc/meminfo (Linux 6.6's meminfo_proc_show on the emulator): its lines in its order, each name
/// with its colon padded to 16 characters and the value in kB right-aligned in 8. Cached is what may be used beyond
/// the free memory, so that ActivityManager's availMem (free plus cached) is MemAvailable; Buffers, swap and the
/// kernel's own counts are 0, and VmallocTotal is arm64's with 48-bit addresses.
std::string meminfo() {
    const auto host = memory();
    const std::uint64_t total = host.total / 1024, free = host.free / 1024, available = host.available / 1024;
    const std::pair<std::string_view, std::uint64_t> lines[] = {
        {"MemTotal", total}, {"MemFree", free}, {"MemAvailable", available}, {"Buffers", 0},
        {"Cached", available - free}, {"SwapCached", 0}, {"Active", 0}, {"Inactive", 0}, {"Active(anon)", 0},
        {"Inactive(anon)", 0}, {"Active(file)", 0}, {"Inactive(file)", 0}, {"Unevictable", 0}, {"Mlocked", 0},
        {"SwapTotal", 0}, {"SwapFree", 0}, {"Dirty", 0}, {"Writeback", 0}, {"AnonPages", 0}, {"Mapped", 0},
        {"Shmem", 0}, {"KReclaimable", 0}, {"Slab", 0}, {"SReclaimable", 0}, {"SUnreclaim", 0}, {"KernelStack", 0},
        {"ShadowCallStack", 0}, {"PageTables", 0}, {"SecPageTables", 0}, {"NFS_Unstable", 0}, {"Bounce", 0},
        {"WritebackTmp", 0}, {"CommitLimit", 0}, {"Committed_AS", 0}, {"VmallocTotal", 257687552},
        {"VmallocUsed", 0}, {"VmallocChunk", 0}, {"Percpu", 0}, {"AnonHugePages", 0}, {"ShmemHugePages", 0},
        {"ShmemPmdMapped", 0}, {"FileHugePages", 0}, {"FilePmdMapped", 0}, {"CmaTotal", 0}, {"CmaFree", 0}};
    std::string text;
    for (const auto &[name, kilobytes] : lines) {
        text += std::format("{:<16}{:>8} kB\n", std::string(name) + ":", kilobytes);
    }
    return text;
}

// --- /proc/cpuinfo -------------------------------------------------------------------------------------

/// What Linux's c_show writes for each online CPU (ADR-0047 c): the Features line names the bits the guest is told
/// (hwcap.h), and BogoMIPS comes from the counter's frequency as Linux takes loops_per_jiffy from the architected
/// timer, with Android's HZ of 250. The MIDR fields are those Android 15 shows on Apple's hypervisor: XNU does not
/// let EL0 read the device's own.
std::string cpuinfo() {
    int cpus = 1;
    std::size_t length = sizeof cpus;
    if (::sysctlbyname("hw.activecpu", &cpus, &length, nullptr, 0) != 0 || cpus < 1) cpus = 1;
    std::uint64_t frequency = 0;
    length = sizeof frequency;
    if (::sysctlbyname("hw.tbfrequency", &frequency, &length, nullptr, 0) != 0 || frequency == 0) {
        frequency = 24'000'000;  // the counter of every Apple CPU
    }
    const std::uint64_t jiffy = frequency / 250;
    const std::string features = hwcap::features(hwcap::guest());
    std::string text;
    for (int cpu = 0; cpu < cpus; ++cpu) {
        text += std::format("processor\t: {}\nBogoMIPS\t: {}.{:02}\nFeatures\t:{}{}\nCPU implementer\t: 0x61\n"
                            "CPU architecture: 8\nCPU variant\t: 0x0\nCPU part\t: 0x000\nCPU revision\t: 0\n\n",
                            cpu, jiffy / 2000, jiffy / 20 % 100, features.empty() ? "" : " ", features);
    }
    return text;
}

// --- /proc/self/stat -----------------------------------------------------------------------------------

/// Elf64_Phdr.
struct ProgramHeader {
    std::uint32_t type, flags;
    std::uint64_t offset, vaddr, paddr, filesz, memsz, align;
};
constexpr std::uint32_t pt_load = 1;
constexpr std::uint32_t pf_x = 1;
constexpr std::uint32_t pf_w = 2;
constexpr std::uint64_t small_page_size = 4096;  // the pages of a library laid out for 4 KiB (ADR-0007)

/// What Linux's ELF loader records of the program's segments (load_elf_binary): its code, its data
/// and where its heap would start.
struct ProgramRanges {
    std::uint64_t start_code = 0, end_code = 0, start_data = 0, end_data = 0, start_brk = 0;
};

ProgramRanges program_ranges() {
    ProgramRanges ranges;
    const auto objects = dl::mapped_objects();
    if (objects.empty() || objects.front().program_headers == nullptr) return ranges;
    const auto &program = objects.front();
    const auto *headers = static_cast<const ProgramHeader *>(program.program_headers);
    std::uint64_t start_code = ~std::uint64_t{0}, brk = 0;
    for (std::size_t index = 0; index < program.program_header_count; ++index) {
        const auto &header = headers[index];
        if (header.type != pt_load) continue;
        const bool code = (header.flags & pf_x) != 0;
        if (code) start_code = std::min(start_code, header.vaddr);
        ranges.start_data = std::max(ranges.start_data, header.vaddr);
        if (code) ranges.end_code = std::max(ranges.end_code, header.vaddr + header.filesz);
        ranges.end_data = std::max(ranges.end_data, header.vaddr + header.filesz);
        brk = std::max(brk, header.vaddr + header.memsz);
    }
    if (start_code == ~std::uint64_t{0}) start_code = 0;
    ranges.start_code = program.bias + start_code;
    ranges.end_code += program.bias;
    ranges.start_data += program.bias;
    ranges.end_data += program.bias;
    ranges.start_brk = page_up(program.bias + brk);
    return ranges;
}

std::uint64_t ticks_of(const timeval &time) {
    return static_cast<std::uint64_t>(time.tv_sec) * ticks_per_second +
           static_cast<std::uint64_t>(time.tv_usec) / (1'000'000 / ticks_per_second);
}

/// The name of the main thread, the comm of /proc: 15 characters at most (TASK_COMM_LEN). Its guest thread's comm
/// while it lives (threads.h), else its host name, else the program's.
std::string main_thread_name(State &current) {
    if (const auto comm = apkrt::threads::comm(::getpid())) return *comm;
    std::string name = current.program;
    if (current.has_main_thread) {
        char own[64] = {};
        // ESRCH once the thread is gone: then the program's name.
        if (::pthread_getname_np(current.main_thread, own, sizeof own) == 0 && own[0] != '\0') name = own;
    }
    return name.substr(0, 15);
}

/// What /proc/self/task/<tid> shows of one living guest thread: its comm, its state as the letter of Linux's
/// task_state_array (from its host thread's run state), and its CPU times.
struct ThreadView {
    std::string comm;
    char state = 'R';
    timeval user{}, system{};
};

/// Linux's state letter for a Darwin run state: running, stopped, sleeping (a wait), disk sleep (uninterruptible).
char state_letter(int run_state) {
    switch (run_state) {
        case TH_STATE_STOPPED: return 'T';
        case TH_STATE_WAITING: return 'S';
        case TH_STATE_UNINTERRUPTIBLE: return 'D';
        default: return 'R';
    }
}

/// The view of the living guest thread `tid`, or nullopt when there is none. Its host thread is asked while the
/// registry holds the thread, so it cannot end in between.
std::optional<ThreadView> thread_view(std::int32_t tid) {
    std::optional<ThreadView> view;
    apkrt::threads::find(tid, [&](apkrt::threads::GuestThread &thread) {
        view.emplace();
        const pthread_t host = thread.signals.host.load();
        if (host == nullptr) return;  // a clone child that has not started: running, no time yet
        thread_basic_info_data_t info{};
        mach_msg_type_number_t count = THREAD_BASIC_INFO_COUNT;
        if (::thread_info(::pthread_mach_thread_np(host), THREAD_BASIC_INFO, reinterpret_cast<thread_info_t>(&info),
                          &count) != KERN_SUCCESS) {
            return;
        }
        view->state = state_letter(info.run_state);
        view->user = {info.user_time.seconds, info.user_time.microseconds};
        view->system = {info.system_time.seconds, info.system_time.microseconds};
    });
    if (!view) return std::nullopt;
    const auto comm = apkrt::threads::comm(tid);
    if (!comm) return std::nullopt;  // it ended right after
    view->comm = *comm;
    return view;
}

/// The 52 fields of do_task_stat: for the process as a whole, or with `one` for one thread (proc_tid_stat), whose
/// ID, comm, state and CPU times replace the process's. Its fault counts and start time stay the process's.
std::string stat_line(const std::optional<std::pair<std::int32_t, ThreadView>> &one = std::nullopt) {
    auto &current = state();
    std::unique_lock lock(current.mutex);
    std::string comm = main_thread_name(current);
    const auto stack_start = current.stack_start, start_ticks = current.start_ticks;
    const auto arguments_begin = current.arguments_begin, arguments_end = current.arguments_end;
    const auto environment_begin = current.environment_begin, environment_end = current.environment_end;
    lock.unlock();

    rusage usage{};
    ::getrusage(RUSAGE_SELF, &usage);
    mach_task_basic_info_data_t task{};
    mach_msg_type_number_t count = MACH_TASK_BASIC_INFO_COUNT;
    ::task_info(::mach_task_self(), MACH_TASK_BASIC_INFO, reinterpret_cast<task_info_t>(&task), &count);
    long threads = 0;
    apkrt::threads::for_each([&](apkrt::threads::GuestThread &) { ++threads; });
    const auto program = program_ranges();
    int pid = ::getpid();
    char state_char = 'R';
    timeval user = usage.ru_utime, system = usage.ru_stime;
    if (one) {
        pid = one->first;
        comm = one->second.comm;
        state_char = one->second.state;
        user = one->second.user;
        system = one->second.system;
    }

    return std::format(
        "{} ({}) {} {} {} {} 0 -1 4194304 {} 0 {} 0 {} {} 0 0 20 0 {} 0 {} {} {} 18446744073709551615 {} {} {} 0 0 "
        "0 0 0 0 0 0 0 17 0 0 0 0 0 0 {} {} {} {} {} {} {} 0\n",
        pid, comm, state_char, ::getppid(), ::getpgrp(), ::getsid(0), usage.ru_minflt, usage.ru_majflt,
        ticks_of(user), ticks_of(system), std::max(threads, 1L), start_ticks, task.virtual_size,
        task.resident_size / page_size(), program.start_code, program.end_code, stack_start, program.start_data,
        program.end_data, program.start_brk, arguments_begin, arguments_end, environment_begin, environment_end);
}

// --- /proc/self/status ---------------------------------------------------------------------------------

/// The process's umask, which Linux keeps per process: what the guest's umask set last (set_umask), else the one the
/// process started with, read by set_main_stack while it has one thread. Darwin reads a umask only by setting one,
/// and a file another thread creates in between would get the wrong mode.
std::atomic<std::uint32_t> process_umask{022};

/// The process's dumpable flag (dumpable()): 0 at the start, as zygote leaves an app's process.
std::atomic<int> process_dumpable{0};

/// What an Android 15 app process shows where the runtime has no value of its own: no capabilities, the app's
/// seccomp filter, and the emulator kernel's lines, as the emulator's /proc/<pid>/status of an app process
/// shows them (Android 15, 2026-12-03).
constexpr std::string_view no_capabilities = "0000000000000000";
constexpr std::string_view bounding_set = "0000000000000000";
constexpr int no_new_privs = 0, seccomp_mode = 2, seccomp_filters = 1;
constexpr std::string_view store_bypass = "vulnerable";
constexpr std::string_view indirect_branch = "unknown";
constexpr int thp_enabled = 1;
constexpr std::uint64_t signal_queue_limit = 9802;  // RLIMIT_SIGPENDING
constexpr bool hugetlb_line = false;  // CONFIG_HUGETLB_PAGE
constexpr std::string_view mems_allowed = "1";  // %*pb of MAX_NUMNODES bits

/// task_name's escaping (ESCAPE_SPACE | ESCAPE_SPECIAL, string_escape_mem): \f \n \r \t \v, the backslash, \a, \e
/// and the double quote as C escapes, \e as "\e".
std::string escaped_name(std::string_view name) {
    std::string text;
    for (const char byte : name) {
        switch (byte) {
            case '\f': text += "\\f"; break;
            case '\n': text += "\\n"; break;
            case '\r': text += "\\r"; break;
            case '\t': text += "\\t"; break;
            case '\v': text += "\\v"; break;
            case '\\': text += "\\\\"; break;
            case '\a': text += "\\a"; break;
            case '\x1b': text += "\\e"; break;
            case '"': text += "\\\""; break;
            default: text += byte;
        }
    }
    return text;
}

/// The `count` low bits of `bits` (count 1 to 64) as printk's %*pb writes a bitmap (bitmap_string): chunks of 32 bits
/// from the highest, separated by commas, the first as many hex digits as its bits need, the others 8.
std::string bitmap_hex(std::uint64_t bits, unsigned count) {
    std::string text;
    for (unsigned chunk = (count + 31) / 32; chunk-- > 0;) {
        const unsigned width = chunk == (count - 1) / 32 ? ((count - 1) % 32 + 4) / 4 : 8;
        if (!text.empty()) text += ',';
        text += std::format("{:0{}x}", (bits >> (32 * chunk)) & 0xffffffffu, width);
    }
    return text;
}

/// The same bits as %*pbl writes them (bitmap_list_string): ranges "0-5,8", one number for a lone bit.
std::string bitmap_list(std::uint64_t bits, unsigned count) {
    std::string text;
    for (unsigned first = 0; first < count; ++first) {
        if ((bits >> first & 1) == 0) continue;
        unsigned last = first;
        while (last + 1 < count && (bits >> (last + 1) & 1) != 0) ++last;
        if (!text.empty()) text += ',';
        text += last == first ? std::format("{}", first) : std::format("{}-{}", first, last);
        first = last;
    }
    return text;
}

/// A signal set as task_sig's render_sigset_t writes it: 16 hex digits, the highest signal first.
std::string signal_set(std::uint64_t set) {
    return std::format("{:016x}", set);
}

/// Linux 6.6's proc_pid_status (fs/proc/array.c, task_mem in fs/proc/task_mmu.c), for the process as a whole, in its
/// order and format: the ids as the guest's syscalls give them, the memory from the task's VM figures (Rss* from
/// Darwin's internal, external and compressed pages, VmSwap from the compressed ones, as zram is Android's swap),
/// the signals of the thread whose id is the process's, the online CPUs, and an Android app's other lines. With
/// `one`, one thread's (/proc/self/task/<tid>/status): its comm, state, ID and signals; the rest the process's.
std::string status(const std::optional<std::pair<std::int32_t, ThreadView>> &one = std::nullopt) {
    auto &current = state();
    std::unique_lock lock(current.mutex);
    std::string name = escaped_name(main_thread_name(current));
    const auto stack_bytes = current.stack_high - current.stack_low;
    lock.unlock();

    const int pid = ::getpid();
    const int wanted = one ? one->first : pid;  // the thread whose name, state, ID and signals show
    std::string_view state_text = "R (running)";
    if (one) {
        name = escaped_name(one->second.comm);
        constexpr std::pair<char, std::string_view> states[] = {
            {'S', "S (sleeping)"}, {'D', "D (disk sleep)"}, {'T', "T (stopped)"}};
        for (const auto &[letter, text] : states) {
            if (one->second.state == letter) state_text = text;
        }
    }
    // SigPnd is the thread's own pending signals, ShdPnd the process's (signals::pending gives both together; a
    // signal pending in both shows only as the thread's).
    long threads = 0;
    std::uint64_t blocked = 0, own = 0, shared = 0;
    const auto take_signals = [&](const signals::ThreadSignals &thread_signals) {
        blocked = thread_signals.mask.load();
        own = thread_signals.pending.load();
        shared = signals::pending(thread_signals) & ~own;
    };
    bool main_found = false;
    apkrt::threads::for_each([&](apkrt::threads::GuestThread &thread) {
        ++threads;
        if (thread.tid != wanted) return;
        main_found = true;
        take_signals(thread.signals);
    });
    if (!main_found) take_signals(signals::current());
    std::uint64_t ignored = 0, caught = 0;
    for (int signal = 1; signal <= signals::signal_count; ++signal) {
        const auto handler = signals::action(signal).handler;
        if (handler == 1) ignored |= signals::bit(signal);  // SIG_IGN
        if (handler > 1) caught |= signals::bit(signal);    // a handler; 0 is SIG_DFL
    }

    task_vm_info_data_t vm{};
    mach_msg_type_number_t count = TASK_VM_INFO_COUNT;
    ::task_info(::mach_task_self(), TASK_VM_INFO, reinterpret_cast<task_info_t>(&vm), &count);
    const std::uint64_t size = vm.virtual_size / 1024, anon = vm.internal / 1024, file = vm.external / 1024;
    const std::uint64_t rss = anon + file, peak_rss = std::max<std::uint64_t>(vm.resident_size_peak / 1024, rss);
    const auto program = program_ranges();
    const std::uint64_t code = (program.end_code - program.start_code) / 1024, stack = stack_bytes / 1024;
    const std::uint64_t data = size > code + stack ? size - code - stack : 0;

    rusage usage{};
    ::getrusage(RUSAGE_SELF, &usage);
    int cpus = 1;
    std::size_t cpus_size = sizeof cpus;
    if (::sysctlbyname("hw.activecpu", &cpus, &cpus_size, nullptr, 0) != 0 || cpus < 1 || cpus > 64) cpus = 1;
    const auto cpu_count = static_cast<unsigned>(cpus);
    const std::uint64_t cpu_bits = cpu_count == 64 ? ~std::uint64_t{0} : (std::uint64_t{1} << cpu_count) - 1;

    // TracerPid is 0 also while a debugger is attached to the host process for JIT (StikDebug): it is the runtime's
    // helper, not the app's debugger, and the same app on Android has none.
    std::string text = std::format("Name:\t{}\nUmask:\t{:#04o}\nState:\t{}\nTgid:\t{}\nNgid:\t0\nPid:\t{}\n"
                                   "PPid:\t{}\nTracerPid:\t0\n",
                                   name, process_umask.load(), state_text, pid, wanted, ::getppid());
    // Groups is the list getgroups gives (app_groups, never empty), each gid followed by one space as Linux writes it.
    std::string groups;
    for (const auto gid : app_groups()) groups += std::format("{} ", gid);
    text += std::format("Uid:\t{0}\t{0}\t{0}\t{0}\nGid:\t{0}\t{0}\t{0}\t{0}\nFDSize:\t{1}\nGroups:\t{2}\n", app_uid,
                        apkrt::descriptors::capacity(), groups);
    // No NStgid/NSpid/NSpgid/NSsid lines: Linux writes them only with CONFIG_PID_NS, and the Android 15
    // emulator's kernel is built without it (its app processes show none).
    text += "Kthread:\t0\n";
    const std::pair<std::string_view, std::uint64_t> memory_lines[] = {
        {"VmPeak", size}, {"VmSize", size}, {"VmLck", 0}, {"VmPin", 0}, {"VmHWM", peak_rss}, {"VmRSS", rss},
        {"RssAnon", anon}, {"RssFile", file}, {"RssShmem", 0}, {"VmData", data}, {"VmStk", stack},
        {"VmExe", code}, {"VmLib", 0}, {"VmPTE", 0}, {"VmSwap", vm.compressed / 1024}};
    for (const auto &[key, kilobytes] : memory_lines) text += std::format("{}:\t{:>8} kB\n", key, kilobytes);
    if (hugetlb_line) text += std::format("HugetlbPages:\t{:>8} kB\n", 0);
    text += std::format("CoreDumping:\t0\nTHP_enabled:\t{}\nuntag_mask:\t0xffffffffffffff\n", thp_enabled);
    text += std::format("Threads:\t{}\nSigQ:\t0/{}\nSigPnd:\t{}\nShdPnd:\t{}\nSigBlk:\t{}\nSigIgn:\t{}\nSigCgt:\t{}\n",
                        std::max(threads, 1L), signal_queue_limit, signal_set(own), signal_set(shared),
                        signal_set(blocked), signal_set(ignored), signal_set(caught));
    text += std::format("CapInh:\t{0}\nCapPrm:\t{0}\nCapEff:\t{0}\nCapBnd:\t{1}\nCapAmb:\t{0}\n", no_capabilities,
                        bounding_set);
    text += std::format("NoNewPrivs:\t{}\nSeccomp:\t{}\nSeccomp_filters:\t{}\nSpeculation_Store_Bypass:\t{}\n"
                        "SpeculationIndirectBranch:\t{}\n",
                        no_new_privs, seccomp_mode, seccomp_filters, store_bypass, indirect_branch);
    text += std::format("Cpus_allowed:\t{}\nCpus_allowed_list:\t{}\nMems_allowed:\t{}\nMems_allowed_list:\t0\n",
                        bitmap_hex(cpu_bits, cpu_count), bitmap_list(cpu_bits, cpu_count), mems_allowed);
    text += std::format("voluntary_ctxt_switches:\t{}\nnonvoluntary_ctxt_switches:\t{}\n", usage.ru_nvcsw,
                        usage.ru_nivcsw);
    return text;
}

// --- /proc/self/statm ----------------------------------------------------------------------------------

/// Linux 6.6's proc_pid_statm, in the guest's pages: the size, the resident pages, those of them that are files', the
/// code, 0 (lib), data and stack, 0 (dt); from the counts status gives in kB (VmSize, RssAnon and RssFile, VmExe).
std::string statm() {
    task_vm_info_data_t vm{};
    mach_msg_type_number_t count = TASK_VM_INFO_COUNT;
    ::task_info(::mach_task_self(), TASK_VM_INFO, reinterpret_cast<task_info_t>(&vm), &count);
    const std::uint64_t page = page_size();
    const auto program = program_ranges();
    const std::uint64_t size = vm.virtual_size / page, file = vm.external / page, resident = vm.internal / page + file;
    // task_statm: the code from its first page to the end of its last, and the rest of the size as data and stack.
    const std::uint64_t text =
        program.end_code > program.start_code ? (page_up(program.end_code) - page_down(program.start_code)) / page : 0;
    return std::format("{} {} {} {} 0 {} 0\n", size, resident, file, text, size > text ? size - text : 0);
}

// --- /proc/self/cmdline --------------------------------------------------------------------------------

/// What Linux 6.6's get_mm_cmdline reads from the argument block as it is now: [arg_start, arg_end); or, when
/// the block's last byte is no NUL anymore (setproctitle), the string at arg_start with its NUL, read within a
/// page (get_mm_proctitle) and up to the environment's end where the environment follows the arguments.
std::string cmdline() {
    auto &current = state();
    std::unique_lock lock(current.mutex);
    const auto begin = current.arguments_begin, end = current.arguments_end, stack_high = current.stack_high;
    auto environment_begin = current.environment_begin, environment_end = current.environment_end;
    lock.unlock();
    if (begin >= end) return {};
    if (environment_begin != end || environment_end < environment_begin) environment_begin = environment_end = end;
    const auto *const text = reinterpret_cast<const char *>(begin);
    if (text[end - begin - 1] == '\0') return std::string(text, end - begin);
    // A page from arg_start, as far as the stack's memory goes.
    const std::size_t readable = std::min(page_size(), stack_high > begin ? stack_high - begin : 0);
    std::size_t length = ::strnlen(text, readable);
    if (length < readable) ++length;  // with its NUL
    return std::string(text, std::min<std::uint64_t>(length, environment_end - begin));
}

/// [begin, end) of the process's own memory, read without faulting (vm_read_overwrite), as Linux's access_remote_vm
/// reads another mm; nullopt when a page there is not readable.
std::optional<std::string> read_memory(std::uint64_t begin, std::uint64_t end) {
    std::string bytes(end - begin, '\0');
    vm_size_t read = 0;
    if (::vm_read_overwrite(::mach_task_self(), static_cast<vm_address_t>(begin), bytes.size(),
                            reinterpret_cast<vm_address_t>(bytes.data()), &read) != KERN_SUCCESS ||
        read != bytes.size()) {
        return std::nullopt;
    }
    return bytes;
}

/// /proc/self/environ: the environment's strings as they are now, from env_start to env_end (environ_read); empty
/// before the start's stack is known, as for a process that has none yet, or when that memory is gone.
std::string environment() {
    auto &current = state();
    std::unique_lock lock(current.mutex);
    const auto begin = current.environment_begin, end = current.environment_end;
    lock.unlock();
    if (begin >= end) return {};
    return read_memory(begin, end).value_or(std::string());
}

/// /proc/self/auxv: the auxiliary vector the program started with, its pairs up to and with AT_NULL's (auxv_read).
/// The kernel keeps a copy (saved_auxv); the runtime reads the one its loader put above the start's envp, in the
/// stack's top (at most 64 KB of it). Empty before the start's stack is known, or when no AT_NULL ends it there.
std::string auxv() {
    auto &current = state();
    std::unique_lock lock(current.mutex);
    const auto start = current.stack_start, high = current.stack_high;
    lock.unlock();
    if (start == 0 || high <= start) return {};
    const auto top = read_memory(start, std::min<std::uint64_t>(high, start + 64 * 1024) & ~std::uint64_t{7});
    if (!top) return {};
    const auto word = [&top](std::size_t index) {
        std::uint64_t value = 0;
        std::memcpy(&value, top->data() + index * sizeof value, sizeof value);
        return value;
    };
    const std::size_t count = top->size() / sizeof(std::uint64_t);
    if (count == 0 || word(0) >= count) return {};
    std::size_t index = 1 + word(0) + 1;                   // argc, argv and its null
    while (index < count && word(index) != 0) ++index;     // envp
    const std::size_t first = ++index;                     // past envp's null
    while (index + 1 < count && word(index) != 0) index += 2;
    if (index + 1 >= count) return {};
    return top->substr(first * sizeof(std::uint64_t), (index + 2 - first) * sizeof(std::uint64_t));
}

// --- /proc/self/maps -----------------------------------------------------------------------------------

/// A range of the host's address space with its protection, and whether another task shares it (as after a fork),
/// as the host's VM map has it.
struct Region {
    std::uint64_t begin, end;
    int protection;
    bool shared;
};

std::vector<Region> host_regions() {
    std::vector<Region> regions;
    vm_address_t address = 0;
    while (true) {
        vm_size_t size = 0;
        vm_region_basic_info_data_64_t info{};
        mach_msg_type_number_t count = VM_REGION_BASIC_INFO_COUNT_64;
        mach_port_t object = MACH_PORT_NULL;
        if (::vm_region_64(::mach_task_self(), &address, &size, VM_REGION_BASIC_INFO_64,
                           reinterpret_cast<vm_region_info_t>(&info), &count, &object) != KERN_SUCCESS) {
            break;
        }
        if (object != MACH_PORT_NULL) ::mach_port_deallocate(::mach_task_self(), object);
        // The host program's page zero is no mapping on Linux, where nothing lies at address 0.
        if (address != 0) regions.push_back({address, address + size, info.protection, info.shared != 0});
        if (address + size <= address) break;
        address += size;
    }
    return regions;
}

/// A range the guest knows a name for: the main stack, a segment of one of its ELF objects (with the
/// file offset at `begin`), or the zero-filled rest of a segment, which Android's linker names .bss.
struct Label {
    std::uint64_t begin, end;
    std::string name;
    bool file = false;
    std::uint64_t offset = 0;
    std::uint32_t major = 0, minor = 0;
    std::uint64_t inode = 0;
    bool shared = false;    // a MAP_SHARED file's
    bool writable = false;  // a file's open for writing (FileMapping::writable)
    // A LOAD segment without PF_W and PF_X: Android's linker maps it r--, where the converter's run of non-writable
    // pages, which holds R and R E segments alike, has it r-x (see shown_protection).
    bool read_only_segment = false;
};

/// The protection maps shows for a part of a host region of protection `host` that `label` names: a read-only
/// segment's r-- while the host has the r-x the converter gave it; else the host's, so that a guest mprotect shows.
int shown_protection(int host, const Label *label) {
    const int code = VM_PROT_READ | VM_PROT_EXECUTE;
    return label != nullptr && label->read_only_segment && (host & code) == code && (host & VM_PROT_WRITE) == 0
               ? VM_PROT_READ
               : host;
}

/// The device and inode a mapped object's lines show: those the guest's stat gives for the file at its name, so that
/// a line and its file agree as on Android; the container's, the file the object's pages come from, where the guest
/// finds no file there yet, which a library file dl.cpp writes there later shows as well (vfs::show_identity).
vfs::Identity object_identity(const dl::MappedObject &object) {
    struct stat status{};
    if (object.path.starts_with('/')) {
        if (const auto host = vfs::present_host_path(object.path); host && ::stat(host->c_str(), &status) == 0) {
            return vfs::shown_identity({status.st_dev, status.st_ino});
        }
    }
    if (::stat(object.container.c_str(), &status) != 0) return {};
    return {status.st_dev, status.st_ino};
}

std::vector<Label> guest_labels() {
    std::vector<Label> labels;
    {
        auto &current = state();
        const std::lock_guard lock(current.mutex);
        if (current.stack_high > current.stack_low) {
            labels.push_back({.begin = current.stack_low, .end = current.stack_high, .name = "[stack]"});
        }
        for (const auto &mapping : current.files) {
            labels.push_back({.begin = mapping.begin, .end = mapping.end, .name = mapping.path, .file = true,
                              .offset = mapping.offset, .major = mapping.major, .minor = mapping.minor,
                              .inode = mapping.inode, .shared = mapping.shared, .writable = mapping.writable});
        }
    }
    for (const auto &object : dl::mapped_objects()) {
        // The vDSO ("[vdso]") is a special mapping, of no file: device, inode and offset 0 and no link in map_files,
        // as Linux's _install_special_mapping leaves its vm_file null.
        const bool special = object.path.starts_with('[');
        const auto identity = special ? vfs::Identity{} : object_identity(object);
        const auto device = static_cast<std::uint32_t>(identity.device);
        Label file{.begin = 0, .end = 0, .name = object.path, .file = !special, .offset = 0,
                   .major = (device >> 24) & 0xff, .minor = device & 0xff'ffff, .inode = identity.inode};
        if (object.program_headers == nullptr) {
            file.begin = object.image_begin;
            file.end = object.image_end;
            labels.push_back(file);
            continue;
        }
        const auto *headers = static_cast<const ProgramHeader *>(object.program_headers);
        // A library laid out for 4 KiB pages keeps the lines a 4 KiB device shows: the converter moved its
        // image as a whole (ADR-0007), so its first line starts at the bias, where crash reporters expect
        // file offset 0, and no line starts in the page before it.
        std::uint64_t granule = page_size();
        for (std::size_t index = 0; index < object.program_header_count; ++index) {
            if (headers[index].type == pt_load && headers[index].align < granule) granule = small_page_size;
        }
        const auto granule_down = [&](std::uint64_t address) { return address & ~(granule - 1); };
        const auto granule_up = [&](std::uint64_t address) { return granule_down(address + granule - 1); };
        for (std::size_t index = 0; index < object.program_header_count; ++index) {
            const auto &header = headers[index];
            if (header.type != pt_load) continue;
            const std::uint64_t start = object.bias + header.vaddr;
            const std::uint64_t begin = granule_down(start);
            const std::uint64_t file_end = segment_file_end(header.offset, header.filesz, begin, granule);
            const std::uint64_t memory_end = granule_up(start + header.memsz);
            if (file_end > begin) {
                file.begin = begin;
                file.end = file_end;
                file.offset = header.offset >= start - begin ? header.offset - (start - begin) : 0;
                file.read_only_segment = (header.flags & (pf_w | pf_x)) == 0;
                labels.push_back(file);
            }
            if (memory_end > file_end) labels.push_back({.begin = file_end, .end = memory_end, .name = "[anon:.bss]"});
        }
    }
    // In address order and without overlaps: segments that share a page leave it to the first.
    std::sort(labels.begin(), labels.end(), [](const Label &a, const Label &b) { return a.begin < b.begin; });
    std::vector<Label> ordered;
    for (auto &label : labels) {
        if (!ordered.empty() && label.begin < ordered.back().end) {
            const auto cut = std::min(ordered.back().end, label.end);
            if (label.file) label.offset += cut - label.begin;
            label.begin = cut;
        }
        if (label.begin < label.end) ordered.push_back(std::move(label));
    }
    return ordered;
}

/// One line of show_map_vma: the header, and the name after spaces up to column 73 (seq_pad).
void append_line(std::string &text, std::uint64_t begin, std::uint64_t end, int protection, const Label *label,
                 std::uint64_t offset) {
    const std::size_t line_start = text.size();
    text += std::format("{:08x}-{:08x} {}{}{}{} {:08x} {:02x}:{:02x} {} ", begin, end,
                        (protection & VM_PROT_READ) ? 'r' : '-', (protection & VM_PROT_WRITE) ? 'w' : '-',
                        (protection & VM_PROT_EXECUTE) ? 'x' : '-', label != nullptr && label->shared ? 's' : 'p',
                        label != nullptr && label->file ? offset : 0,
                        label != nullptr ? label->major : 0, label != nullptr ? label->minor : 0,
                        label != nullptr ? label->inode : 0);
    if (label != nullptr) {
        constexpr std::size_t width = 25 + sizeof(void *) * 6 - 1;
        if (text.size() - line_start < width) text.append(width - (text.size() - line_start), ' ');
        text += ' ';
        text += label->name;
    }
    text += '\n';
}

/// A line of /proc/self/maps: part of one host mapping, with one name or none.
struct Piece {
    std::uint64_t begin, end;
    int protection;
    bool shared;
    const Label *label;
    std::uint64_t offset;
};

/// The host's mappings, each cut where the guest knows a name for a part of it (`labels`, into which the pieces
/// point). Whatever only the host maps stays anonymous, so that no host path reaches the guest. Neighbours with the
/// same protection and name, a file's at following offsets, are one piece, as Linux merges them.
std::vector<Piece> pieces_of(const std::vector<Label> &labels) {
    std::vector<Piece> pieces;
    const auto add = [&](const Piece &piece) {
        if (!pieces.empty()) {
            auto &last = pieces.back();
            const bool same_name = last.label == piece.label ||
                                   (last.label != nullptr && piece.label != nullptr &&
                                    last.label->name == piece.label->name && last.label->shared == piece.label->shared);
            const bool following = last.label == nullptr || !last.label->file ||
                                   last.offset + (last.end - last.begin) == piece.offset;
            if (last.end == piece.begin && last.protection == piece.protection && last.shared == piece.shared &&
                same_name && following) {
                last.end = piece.end;
                return;
            }
        }
        pieces.push_back(piece);
    };
    std::size_t next_label = 0;
    for (const auto &region : host_regions()) {
        for (std::uint64_t at = region.begin; at < region.end;) {
            while (next_label < labels.size() && labels[next_label].end <= at) ++next_label;
            if (next_label < labels.size() && labels[next_label].begin <= at) {
                const auto &label = labels[next_label];
                const auto end = std::min(region.end, label.end);
                add({at, end, shown_protection(region.protection, &label), region.shared, &label,
                     label.offset + (at - label.begin)});
                at = end;
            } else {
                const auto end =
                    next_label < labels.size() ? std::min(region.end, labels[next_label].begin) : region.end;
                add({at, end, region.protection, region.shared, nullptr, 0});
                at = end;
            }
        }
    }
    return pieces;
}

/// Whether a session logged its first read of maps (note_maps_read).
std::atomic<bool> logged_maps_read{false};

/// In a real session (MINATO_LOADER_LOG), one line at the first open of maps, so that a device log shows which
/// identity its library lines give: how many loaded objects it names by a path, at how many of those the guest finds a
/// file now (their lines give that file's device and inode; the others give their container's, which dl's library
/// file shows once it is written), and whether [vdso] is there as a mapping of no file. Counts only, no names:
/// "I/apkrt   : maps read: 41 libraries by path, 12 with a file at it, [vdso] of no file".
void note_maps_read() {
    if (::getenv("MINATO_LOADER_LOG") == nullptr) return;
    if (logged_maps_read.exchange(true, std::memory_order_relaxed)) return;
    std::size_t named = 0, present = 0;
    bool vdso = false;
    for (const auto &object : dl::mapped_objects()) {
        if (object.path == "[vdso]") vdso = true;
        if (!object.path.starts_with('/')) continue;
        ++named;
        struct stat status{};
        const auto host = vfs::present_host_path(object.path);
        if (host && ::stat(host->c_str(), &status) == 0) ++present;
    }
    char line[160];
    const int length = std::snprintf(line, sizeof line,
                                     "I/apkrt   : maps read: %zu libraries by path, %zu with a file at it, [vdso] %s\n",
                                     named, present, vdso ? "of no file" : "absent");
    if (length > 0) {
        static_cast<void>(::write(STDERR_FILENO, line, std::min(static_cast<std::size_t>(length), sizeof line - 1)));
    }
}

/// /proc/self/maps: a line for each piece.
std::string maps() {
    const auto labels = guest_labels();
    std::string text;
    for (const auto &piece : pieces_of(labels)) {
        append_line(text, piece.begin, piece.end, piece.protection, piece.label, piece.offset);
    }
    return text;
}

/// show_smap's sizes of a piece (Linux 6.6), in the form Android 15's emulator writes them [verified, 2026-10-07]:
/// each name, then its value in kB right-aligned to column 24. The host's pages say what is resident, dirty,
/// referenced and anonymous (mincore): a page dirty in the file cache counts, as Linux's PageDirty does, so a
/// freshly written file reads dirty until it is written back. A region the host shares with another task holds
/// shared pages, as Linux counts a page mapped by more than one process; Pss stays Rss, since the number of sharers
/// is unknown. Nothing is swapped or huge, so the rest is 0.
void append_sizes(std::string &text, const Piece &piece) {
    const std::uint64_t page = page_size(), length = piece.end - piece.begin;
    std::uint64_t resident = 0, dirty = 0, referenced = 0, anonymous = 0;
    std::vector<char> pages(static_cast<std::size_t>(length / page));
    if (!pages.empty() && ::mincore(reinterpret_cast<void *>(piece.begin), length, pages.data()) == 0) {
        for (const char flags : pages) {
            if ((flags & MINCORE_INCORE) == 0) continue;
            ++resident;
            if (flags & (MINCORE_MODIFIED | MINCORE_MODIFIED_OTHER)) ++dirty;
            if (flags & (MINCORE_REFERENCED | MINCORE_REFERENCED_OTHER)) ++referenced;
            if (flags & MINCORE_ANONYMOUS) ++anonymous;
        }
    }
    const auto field = [&](std::string_view name, std::uint64_t kilobytes) {
        text += std::format("{:<16}{:>8} kB\n", std::string(name) + ":", kilobytes);
    };
    const auto kb = [page](std::uint64_t pages_count) { return pages_count * page / 1024; };
    field("Size", length / 1024);
    field("KernelPageSize", page / 1024);
    field("MMUPageSize", page / 1024);
    field("Rss", kb(resident));
    field("Pss", kb(resident));
    field("Pss_Dirty", kb(dirty));
    field("Shared_Clean", piece.shared ? kb(resident - dirty) : 0);
    field("Shared_Dirty", piece.shared ? kb(dirty) : 0);
    field("Private_Clean", piece.shared ? 0 : kb(resident - dirty));
    field("Private_Dirty", piece.shared ? 0 : kb(dirty));
    field("Referenced", kb(referenced));
    field("Anonymous", kb(anonymous));
    for (const std::string_view name : {"KSM", "LazyFree", "AnonHugePages", "ShmemPmdMapped", "FilePmdMapped",
                                        "Shared_Hugetlb", "Private_Hugetlb", "Swap", "SwapPss", "Locked"}) {
        field(name, 0);
    }
    text += std::format("{:<16}{:>8}\n", "THPeligible:", 0);
    // show_smap_vma_flags: the mnemonics in the order of their bits, each with a space after it. A private mapping
    // that is writable is accounted (VM_ACCOUNT, "ac"); a MAP_SHARED file's says "sh" and "ms" instead, as for a
    // file open for writing.
    const bool writable = (piece.protection & VM_PROT_WRITE) != 0;
    const bool shared = piece.label != nullptr && piece.label->shared;
    text += "VmFlags: ";
    if (piece.protection & VM_PROT_READ) text += "rd ";
    if (writable) text += "wr ";
    if (piece.protection & VM_PROT_EXECUTE) text += "ex ";
    if (shared) text += "sh ";
    text += shared ? "mr mw me ms " : "mr mw me ";
    if (writable && !shared) text += "ac ";
    text += '\n';
}

/// /proc/self/smaps: each line of maps, then its sizes.
std::string smaps() {
    const auto labels = guest_labels();
    std::string text;
    for (const auto &piece : pieces_of(labels)) {
        append_line(text, piece.begin, piece.end, piece.protection, piece.label, piece.offset);
        append_sizes(text, piece);
    }
    return text;
}

// --- Paths ---------------------------------------------------------------------------------------------

/// The part of `path` below this process's directory, /proc/self/ or /proc/<pid>/: "stat", "fd/3";
/// nullopt for every other path.
std::optional<std::string_view> own_entry(std::string_view path) {
    constexpr std::string_view proc = "/proc/";
    if (!path.starts_with(proc)) return std::nullopt;
    path.remove_prefix(proc.size());
    const auto slash = path.find('/');
    if (slash == std::string_view::npos) return std::nullopt;
    const auto process = path.substr(0, slash);
    if (process != "self" && process != std::to_string(::getpid())) return std::nullopt;
    return path.substr(slash + 1);
}

/// A host descriptor of an unlinked temporary file holding `contents`, at its start; -1 with errno.
int file_with(const std::string &contents) {
    char directory[PATH_MAX] = {};
    const auto length = ::confstr(_CS_DARWIN_USER_TEMP_DIR, directory, sizeof directory);
    std::string pattern = length > 0 && length <= sizeof directory ? directory : "/tmp/";
    if (!pattern.ends_with('/')) pattern += '/';
    pattern += "apkrt-proc-XXXXXX";
    const int host = ::mkostemp(pattern.data(), O_CLOEXEC);
    if (host < 0) return -1;
    ::unlink(pattern.c_str());
    for (std::size_t written = 0; written < contents.size();) {
        const auto count = ::write(host, contents.data() + written, contents.size() - written);
        if (count < 0) {
            if (errno == EINTR) continue;
            const int error = errno;
            ::close(host);
            errno = error;
            return -1;
        }
        written += static_cast<std::size_t>(count);
    }
    ::lseek(host, 0, SEEK_SET);
    return host;
}

/// What a link of /proc/self/fd shows for `fd`: the guest's path of its file, or Linux's name for what
/// has none. Nullopt when `fd` is not open, or its file lies outside every mount.
std::optional<std::string> descriptor_target(int fd) {
    const auto description = descriptors::get(fd);
    if (!description) return std::nullopt;
    if (const auto *file = memfd::as_file(*description)) return memfd::link_text(*file);
    if (!description->written_path.empty()) return description->written_path;
    using Kind = descriptors::Description::Kind;
    if (description->kind() == Kind::eventfd) return "anon_inode:[eventfd]";
    if (description->kind() == Kind::timerfd) return "anon_inode:[timerfd]";
    if (description->kind() == Kind::epoll) return "anon_inode:[eventpoll]";
    if (description->kind() == Kind::inotify) return "anon_inode:inotify";  // no brackets, as Linux names it
    struct stat status{};
    if (::fstat(description->host(), &status) != 0) return std::nullopt;
    if (description->kind() == Kind::channel || S_ISSOCK(status.st_mode)) {
        return std::format("socket:[{}]", status.st_ino);
    }
    if (S_ISFIFO(status.st_mode)) return std::format("pipe:[{}]", status.st_ino);
    char host_path[MAXPATHLEN];
    if (::fcntl(description->host(), F_GETPATH, host_path) != 0) return std::nullopt;
    return vfs::guest_path(host_path);
}

/// A comm file of /proc: reads show the thread's name at the open, as the guest reads it at once; a write renames
/// the thread (write_comm), when it was opened for writing. `access` is the guest's access mode (O_RDONLY, O_WRONLY or
/// O_RDWR, the same numbers on Linux and Darwin), which its link in /proc/self/fd shows.
struct CommFile final : descriptors::Description {
    CommFile(int host, bool nonblocking, std::int32_t thread, int access_mode)
        : Description(host, false, false, nonblocking), tid(thread), access(access_mode), writable(access_mode != 0) {}
    const std::int32_t tid;
    const int access;
    const bool writable;
};

/// tracefs's trace_marker opened for writing (open): its host descriptor is /dev/null's read-only, so write, writev,
/// pwrite and pwritev fail with EBADF, as tracing_mark_write does while the ring buffer is off ("return as if not
/// open for write", kernel/trace/trace.c in Linux 6.6); F_GETFL and /proc/self/fd show the guest's O_WRONLY
/// (guest_access).
struct TraceMarkerFile final : descriptors::Description {
    TraceMarkerFile(int host, bool nonblocking) : Description(host, false, false, nonblocking) {}
};

/// The guest paths of tracefs's folder and its trace_marker, which libcutils' atrace opens first (trace-dev.cpp;
/// the one below /sys/kernel/debug only when this one fails, and debugfs is not mounted on a user build).
constexpr std::string_view tracefs_folder = "/sys/kernel/tracing";
constexpr std::string_view trace_marker = "/sys/kernel/tracing/trace_marker";
/// logd's write socket, where bionic's async-safe log and liblog send their packets.
constexpr std::string_view logd_socket = "/dev/socket/logdw";

/// The name of a file of /dev/__properties__ that `path` names, nullopt for a path outside the folder.
std::optional<std::string_view> properties_entry(std::string_view path) {
    const std::string_view folder = properties::path;
    if (!path.starts_with(folder) || path.size() <= folder.size() + 1 || path[folder.size()] != '/') {
        return std::nullopt;
    }
    return path.substr(folder.size() + 1);
}

/// An entry under /proc/self/ that is one thread's: "comm" (the main thread's) or task/<tid> and what lies in it,
/// as its thread ID and the file's name ("" for the directory); nullopt for another entry. The ID is a number as
/// proc's name_to_int reads it (no sign, no leading zero), not checked against the living threads.
std::optional<std::pair<std::int32_t, std::string_view>> thread_entry(std::string_view entry) {
    if (entry == "comm") return std::pair{static_cast<std::int32_t>(::getpid()), entry};
    constexpr std::string_view task = "task/";
    if (!entry.starts_with(task)) return std::nullopt;
    entry.remove_prefix(task.size());
    const auto slash = entry.find('/');
    const auto number = entry.substr(0, slash);
    std::int32_t tid = 0;
    const auto [end, error] = std::from_chars(number.data(), number.data() + number.size(), tid);
    if (error != std::errc{} || end != number.data() + number.size() || tid <= 0 || number.starts_with('0')) {
        return std::nullopt;
    }
    return std::pair{tid, slash == std::string_view::npos ? std::string_view{} : entry.substr(slash + 1)};
}

/// The guest's new descriptor of a file the runtime wrote, `contents`, at its start, or -errno. Every such file is
/// 0444, also for root, but the comm file of thread `comm_tid` (0 for none), which is 0644 and takes writes.
long open_written(const std::string &contents, std::string name, int linux_flags, std::int32_t comm_tid) {
    constexpr int access_mode = 03, nonblock = 04000, directory = 040000, cloexec = 02000000;
    const int access = linux_flags & access_mode;
    if (access != 0 && comm_tid == 0) return -sys::linux_errno::eacces;
    if (linux_flags & directory) return -sys::linux_errno::enotdir;
    const int host = file_with(contents);
    if (host < 0) return -sys::to_linux_errno(errno);
    const bool nonblocking = (linux_flags & nonblock) != 0;
    std::shared_ptr<descriptors::Description> description;
    if (comm_tid != 0) {
        description = std::make_shared<CommFile>(host, nonblocking, comm_tid, access);
    } else {
        description = std::make_shared<descriptors::Description>(host, false, false, nonblocking);
    }
    description->written_path = std::move(name);
    return descriptors::add(std::move(description), (linux_flags & cloexec) != 0);
}

/// The mode of a link of /proc/self/fd (tid_fd_update_inode, fs/proc/fd.c): r-x for a file open for reading, -wx for
/// one open for writing, rwx for both. Linux opens eventfd, timerfd, epoll and sockets for both, inotify for reading
/// (inotify_init1's O_RDONLY); a pipe's end goes by its direction, a comm file by the guest's open, another file the
/// runtime wrote is read-only, and every other file goes by its host descriptor, which the runtime opens with the
/// guest's access mode (an O_PATH one, which Linux shows without these bits, is the host's read-only open).
std::uint32_t fd_link_mode(const descriptors::Description &description) {
    using Kind = descriptors::Description::Kind;
    using PipeEnd = descriptors::Description::PipeEnd;
    int access = O_RDWR;
    if (const auto *comm = dynamic_cast<const CommFile *>(&description)) {
        access = comm->access;
    } else if (const auto guest = guest_access(description)) {
        access = *guest;
    } else if (description.kind() == Kind::inotify) {
        access = O_RDONLY;
    } else if (description.kind() != Kind::file) {
        access = O_RDWR;
    } else if (description.pipe_end() != PipeEnd::none) {
        access = description.pipe_end() == PipeEnd::reading ? O_RDONLY : O_WRONLY;
    } else if (!description.written_path.empty() && memfd::as_file(description) == nullptr) {
        access = O_RDONLY;
    } else if (const int flags = ::fcntl(description.host(), F_GETFL); flags >= 0) {
        access = flags & O_ACCMODE;
    }
    return access == O_RDONLY ? 0500u : access == O_WRONLY ? 0300u : 0700u;
}

/// The mode of an entry of the process's folder that is the owner's alone in tgid_base_stuff: 0400 (S_IRUSR), mem
/// 0600, as the emulator's readdir of /proc/self lists them (no patch_state, seccomp_cache or ksm entries there);
/// nullopt for another entry.
std::optional<std::uint32_t> ptrace_file_mode(std::string_view entry) {
    if (entry == "mem") return 0600u;
    for (const std::string_view name :
         {"environ", "auxv", "personality", "syscall", "stack", "pagemap", "io", "mountstats"}) {
        if (entry == name) return 0400u;
    }
    return std::nullopt;
}

// --- /proc/self/map_files ------------------------------------------------------------------------------

/// A link of /proc/self/map_files: a piece of /proc/self/maps that maps a file, Linux's vma with a vm_file.
struct MapFilesLink {
    std::uint64_t begin, end;
    std::string path;
    bool writable;
};

/// proc_map_files_readdir's links: one per piece of maps with a file, in address order, as maps cuts and merges them.
std::vector<MapFilesLink> map_files_links() {
    const auto labels = guest_labels();
    std::vector<MapFilesLink> links;
    for (const auto &piece : pieces_of(labels)) {
        if (piece.label != nullptr && piece.label->file) {
            links.push_back({piece.begin, piece.end, piece.label->name, piece.label->writable});
        }
    }
    return links;
}

/// The link `name` names, as proc_map_files_lookup finds it: dname_to_vma_addr reads "start-end" in hex of either case
/// and refuses a leading zero (a lone "0" aside) and anything after the end, then find_exact_vma wants a mapping of a
/// file with exactly that range. Nullopt for every other name, which Linux answers with ENOENT.
std::optional<MapFilesLink> map_files_link(std::string_view name) {
    const auto dash = name.find('-');
    if (dash == std::string_view::npos) return std::nullopt;
    const auto parse = [](std::string_view digits) -> std::optional<std::uint64_t> {
        if (digits.size() > 1 && digits.front() == '0') return std::nullopt;
        std::uint64_t value = 0;
        const auto [end, error] = std::from_chars(digits.data(), digits.data() + digits.size(), value, 16);
        if (error != std::errc{} || end != digits.data() + digits.size()) return std::nullopt;
        return value;
    };
    const auto begin = parse(name.substr(0, dash)), end = parse(name.substr(dash + 1));
    if (!begin || !end) return std::nullopt;
    for (auto &link : map_files_links()) {
        if (link.begin == *begin && link.end == *end) return std::move(link);
    }
    return std::nullopt;
}

/// The name of a link of /proc/self/map_files: "%lx-%lx", without the padding maps gives its ranges.
std::string map_files_name(const MapFilesLink &link) {
    return std::format("{:x}-{:x}", link.begin, link.end);
}

/// A folder of /proc opened: its entries as Linux's readdir lists them, "." and ".." (dir_emit_dots) first. Most are
/// listed at the open; one with a lister (fd, fdinfo) at its first read, once the open gave the folder its number. The
/// host descriptor is /dev/null's, which only carries the description.
struct ListedDirectory final : descriptors::Description {
    using Lister = std::function<std::vector<ListedEntry>()>;
    ListedDirectory(int host, bool nonblocking, std::vector<ListedEntry> listed, Lister later)
        : Description(host, false, false, nonblocking), listed_(std::move(listed)), later_(std::move(later)) {}
    const std::vector<ListedEntry> &entries() const {
        std::call_once(once_, [this] {
            if (later_) listed_ = later_();
        });
        return listed_;
    }

  private:
    mutable std::once_flag once_;
    mutable std::vector<ListedEntry> listed_;  // set once, under once_
    const Lister later_;
};

/// The inode a /proc entry shows in getdents64: procfs gives each a number of its own; FNV-1a of the name, not 0.
std::uint64_t listed_inode(std::string_view name) {
    std::uint64_t hash = 14695981039346656037u;
    for (const char c : name) hash = (hash ^ static_cast<unsigned char>(c)) * 1099511628211u;
    return hash != 0 ? hash : 1;
}

/// The guest's new descriptor of a folder of /proc the runtime lists, `listed` ("." and ".." first) or what `later`
/// gives at the first read, named `name`; EISDIR for an open with a write mode, as Linux's may_open gives a folder.
/// The host descriptor is /dev/null's, which only carries the description. `implied_directory`: fstat answers for it
/// as stat does for a folder no mount holds (descriptors.h), set before the guest can reach the descriptor.
long open_listed(std::vector<ListedEntry> listed, std::string name, int linux_flags,
                 ListedDirectory::Lister later = {}, bool implied_directory = false) {
    constexpr int access_mode = 03, nonblock = 04000, cloexec = 02000000;
    if ((linux_flags & access_mode) != 0) return -sys::linux_errno::eisdir;
    const int host = ::open("/dev/null", O_RDONLY | O_CLOEXEC);
    if (host < 0) return -sys::to_linux_errno(errno);
    auto description =
        std::make_shared<ListedDirectory>(host, (linux_flags & nonblock) != 0, std::move(listed), std::move(later));
    description->written_path = std::move(name);
    description->implied_directory = implied_directory;
    return descriptors::add(std::move(description), (linux_flags & cloexec) != 0);
}

/// The folders of /proc that open() lists besides map_files: /proc, the process's folder (/proc/self, /proc/<pid>),
/// its task and a living thread's task/<tid>. Each lists "." and "..", then what the runtime serves in it, in the
/// order Linux's readdir gives: /proc its files of the system, then self and the process (proc_root_readdir, then
/// proc_pid_readdir); the process's folder in tgid_base_stuff's order and a thread's in tid_base_stuff's, without an
/// entry stat_entry finds absent; task the threads by number. nullopt for another path, else the folder's name (the
/// pid's for self) and its entries.
std::optional<std::pair<std::string, std::vector<ListedEntry>>> served_folder(std::string_view path) {
    constexpr unsigned char dt_dir = 4, dt_reg = 8, dt_lnk = 10;
    const auto pid = std::to_string(::getpid());
    const auto entry = own_entry(path);
    std::string name;
    std::vector<std::pair<std::string, unsigned char>> names;
    if (path == "/proc") {
        name = "/proc";
        names = {{"cpuinfo", dt_reg}, {"meminfo", dt_reg}, {"self", dt_lnk}, {pid, dt_dir}};
    } else if (path == "/proc/self" || path == "/proc/" + pid) {
        name = "/proc/" + pid;
        for (const std::string_view each :
             {"task", "fd", "map_files", "fdinfo", "environ", "auxv", "status", "personality", "comm", "syscall",
              "cmdline", "stat", "statm", "maps", "mem", "cwd", "root", "exe", "mountstats", "smaps", "pagemap",
              "stack", "io"}) {
            const auto served = stat_entry(name + "/" + std::string(each), false);
            if (!served || served->type == StatEntry::Type::absent) continue;
            const auto type = served->type == StatEntry::Type::directory ? dt_dir
                              : served->type == StatEntry::Type::symlink ? dt_lnk
                                                                          : dt_reg;
            names.emplace_back(std::string(each), type);
        }
    } else if (entry && *entry == "task") {
        name = "/proc/" + pid + "/task";
        std::vector<std::int32_t> tids;
        apkrt::threads::for_each([&](apkrt::threads::GuestThread &thread) { tids.push_back(thread.tid); });
        std::sort(tids.begin(), tids.end());
        for (const auto tid : tids) names.emplace_back(std::to_string(tid), dt_dir);
    } else if (const auto thread = entry ? thread_entry(*entry) : std::nullopt; thread && thread->second.empty()) {
        if (!apkrt::threads::comm(thread->first)) return std::nullopt;  // a thread that is gone: open's ENOENT
        name = std::format("/proc/{}/task/{}", pid, thread->first);
        names = {{"status", dt_reg}, {"comm", dt_reg}, {"stat", dt_reg}};
    } else {
        return std::nullopt;
    }
    std::vector<ListedEntry> listed{{".", dt_dir, listed_inode(name)}, {"..", dt_dir, listed_inode("..")}};
    for (auto &[each, type] : names) {
        const auto inode = listed_inode(name + "/" + each);
        listed.push_back({std::move(each), type, inode});
    }
    return std::pair{std::move(name), std::move(listed)};
}

/// openat of /proc/self/map_files (`entry` "map_files") or of one of its links ("map_files/<name>").
long open_map_files(std::string_view entry, std::string name, int linux_flags) {
    constexpr int no_follow = 0100000;
    constexpr unsigned char dt_dir = 4, dt_lnk = 10;
    if (entry != "map_files") {
        // A link: following it is proc_map_files_get_link's, which wants CAP_SYS_ADMIN or CAP_CHECKPOINT_RESTORE in
        // the initial user namespace; an app has neither.
        if (!map_files_link(entry.substr(std::string_view("map_files/").size()))) return -sys::linux_errno::enoent;
        return (linux_flags & no_follow) != 0 ? -sys::linux_errno::eloop : -sys::linux_errno::eperm;
    }
    std::vector<ListedEntry> listed{{".", dt_dir, listed_inode(name)}, {"..", dt_dir, listed_inode("..")}};
    for (const auto &link : map_files_links()) {
        auto link_name = map_files_name(link);
        const auto inode = listed_inode(link_name);
        listed.push_back({std::move(link_name), dt_lnk, inode});
    }
    return open_listed(std::move(listed), std::move(name), linux_flags);
}

/// openat of /proc/self/fd or /proc/self/fdinfo (`entry`): "." and "..", then a link (fd) or a file (fdinfo) per open
/// number in order, listed at the folder's first read, as Linux's proc_readfd_common walks the table at readdir: the
/// folder's own number among them, none that went between the open and the read.
long open_descriptor_folder(std::string_view entry, std::string name, int linux_flags) {
    constexpr unsigned char dt_dir = 4, dt_reg = 8, dt_lnk = 10;
    const unsigned char type = entry == "fd" ? dt_lnk : dt_reg;
    auto later = [name, type] {
        std::vector<ListedEntry> listed{{".", dt_dir, listed_inode(name)}, {"..", dt_dir, listed_inode("..")}};
        for (int fd = 0, end = descriptors::capacity(); fd < end; ++fd) {  // every open number lies below capacity()
            if (!descriptors::get(fd)) continue;
            auto number = std::to_string(fd);
            const auto inode = listed_inode(name + "/" + number);
            listed.push_back({std::move(number), type, inode});
        }
        return listed;
    };
    return open_listed({}, std::move(name), linux_flags, std::move(later));
}

/// The number a name of fd/ or fdinfo/ gives, as proc's name_to_int reads it: digits only, no leading zero but "0"
/// itself; nullopt for another name.
std::optional<int> descriptor_number(std::string_view name) {
    if (name.empty() || (name.size() > 1 && name.front() == '0')) return std::nullopt;
    int fd = -1;
    const auto [end, error] = std::from_chars(name.data(), name.data() + name.size(), fd);
    if (error != std::errc{} || end != name.data() + name.size() || fd < 0) return std::nullopt;
    return fd;
}

/// What /proc/self/fdinfo/<fd> shows (seq_show, fs/proc/fd.c): the open file's position, its status flags in octal as
/// F_GETFL gives them with O_CLOEXEC when the number has it, its mount and its inode; nullopt when `fd` is not open.
/// The mount is told by the file's device as fstat gives it, as the runtime keeps no mount ids. Linux adds lines of the
/// file's kind (an eventfd's count, an epoll's targets, an inotify's watches, a timerfd's clock) and of its locks,
/// which the runtime does not show.
std::optional<std::string> fdinfo(int fd) {
    constexpr int f_getfl = 3, o_cloexec = 02000000;
    const auto description = descriptors::get(fd);
    if (!description) return std::nullopt;
    const long flags = sys::sys_fcntl(fd, f_getfl, 0);
    const long close_on_exec = descriptors::close_on_exec(fd);
    struct {
        std::uint64_t dev;
        std::uint64_t ino;
        std::uint8_t rest[112];
    } status{};  // Linux's struct stat on arm64, its first two fields
    static_assert(sizeof status == 128);
    if (flags < 0 || close_on_exec < 0 || sys::sys_fstat(fd, reinterpret_cast<std::uint64_t>(&status)) != 0) {
        return std::nullopt;  // closed meanwhile
    }
    // f_pos: a pipe's, a socket's and an anonymous file's stays 0.
    off_t position = 0;
    if (description->kind() == descriptors::Description::Kind::file) {
        position = std::max<off_t>(::lseek(description->host(), 0, SEEK_CUR), 0);
    }
    const auto mount = static_cast<std::uint32_t>(status.dev & 0x7fffffff);
    return std::format("pos:\t{}\nflags:\t0{:o}\nmnt_id:\t{}\nino:\t{}\n", position,
                       flags | (close_on_exec != 0 ? o_cloexec : 0), mount != 0 ? mount : 1, status.ino);
}

}  // namespace

const std::vector<ListedEntry> *listed_entries(const descriptors::Description &description) {
    const auto *listed = dynamic_cast<const ListedDirectory *>(&description);
    return listed != nullptr ? &listed->entries() : nullptr;
}

std::string program_name() {
    const std::string arguments = cmdline();
    return arguments.substr(0, arguments.find('\0'));
}

void set_main_stack(std::uint64_t low, std::uint64_t high, std::uint64_t start) {
    auto &current = state();
    const std::lock_guard lock(current.mutex);
    current.stack_low = low;
    current.stack_high = high;
    current.stack_start = start;
    current.start_ticks = clock_gettime_nsec_np(CLOCK_MONOTONIC) / (1'000'000'000 / ticks_per_second);  // F10
    // The umask the process starts with, read while it has one thread (status, process_umask).
    const mode_t started_with = ::umask(022);
    ::umask(started_with);
    process_umask = static_cast<std::uint32_t>(started_with);
    // argc, argv and envp at the start stack pointer, as the program finds them: where their strings lie.
    current.arguments_begin = current.arguments_end = current.environment_begin = current.environment_end = 0;
    if (start == 0) return;
    const auto *words = reinterpret_cast<const std::uint64_t *>(start);
    const auto *arguments = reinterpret_cast<const char *const *>(words + 1);
    std::tie(current.arguments_begin, current.arguments_end) = strings_range(arguments);
    std::tie(current.environment_begin, current.environment_end) = strings_range(arguments + words[0] + 1);
}

void set_umask(std::uint32_t mask) {
    process_umask = mask & 0777;
}

int dumpable() {
    return process_dumpable.load(std::memory_order_relaxed);
}

void set_dumpable(int value) {
    process_dumpable.store(value == 1 ? 1 : 0, std::memory_order_relaxed);
}

void set_main_thread(pthread_t thread, std::string_view program) {
    auto &current = state();
    const std::lock_guard lock(current.mutex);
    current.has_main_thread = true;
    current.main_thread = thread;
    current.program = program;
}

void set_executable(std::string_view path) {
    auto &current = state();
    const std::lock_guard lock(current.mutex);
    current.executable = path.starts_with('/')
                             ? std::string(path)
                             : (std::filesystem::path(vfs::working_directory()) / path).lexically_normal().string();
}

void map_file(std::uint64_t begin, std::uint64_t end, int fd, std::uint64_t offset, bool shared) {
    const auto description = descriptors::get(fd);
    const auto path = descriptor_target(fd);
    if (!description || !path) return;  // a file outside every mount stays anonymous, as the host's own do
    // The device and inode fstat gives the guest for the file, as Linux's line gives its vm_file's: a library file
    // dl.cpp wrote shows its container's (vfs::show_identity), a file of /dev/__properties__ its own (stat_entry).
    struct {
        std::uint64_t dev, ino;
        std::uint8_t rest[112];
    } status{};  // Linux's struct stat on arm64, its first two fields
    static_assert(sizeof status == 128);
    if (sys::sys_fstat(fd, reinterpret_cast<std::uint64_t>(&status)) != 0) status = {};
    const auto major = static_cast<std::uint32_t>((status.dev >> 8) & 0xfff);
    const auto minor = static_cast<std::uint32_t>((status.dev & 0xff) | ((status.dev >> 12) & 0xfff00));
    // The host descriptor has the guest's access mode (sys_openat): opened for writing, its map_files link is 0600.
    const int access = ::fcntl(description->host(), F_GETFL);
    const bool writable = access >= 0 && (access & O_ACCMODE) != O_RDONLY;
    auto &current = state();
    const std::lock_guard lock(current.mutex);
    forget(current, begin, end);
    insert(current, {.begin = begin, .end = end, .path = *path, .offset = offset, .major = major, .minor = minor,
                     .inode = status.ino, .shared = shared, .writable = writable});
}

void unmap(std::uint64_t begin, std::uint64_t end) {
    auto &current = state();
    const std::lock_guard lock(current.mutex);
    forget(current, begin, end);
}

bool range_is_file_backed(std::uint64_t begin, std::uint64_t end) {
    auto &current = state();
    const std::lock_guard lock(current.mutex);
    for (const auto &mapping : current.files) {
        if (mapping.begin < end && mapping.end > begin) return true;
    }
    return false;
}

std::optional<MappedFile> file_mapping_at(std::uint64_t address) {
    auto &current = state();
    const std::lock_guard lock(current.mutex);
    for (const auto &mapping : current.files) {
        if (mapping.begin <= address && address < mapping.end) {
            return MappedFile{.begin = mapping.begin, .end = mapping.end, .offset = mapping.offset,
                              .path = mapping.path, .major = mapping.major, .minor = mapping.minor,
                              .inode = mapping.inode};
        }
    }
    return std::nullopt;
}

void remap(std::uint64_t from, std::uint64_t old_length, std::uint64_t to, std::uint64_t new_length) {
    auto &current = state();
    const std::lock_guard lock(current.mutex);
    const std::uint64_t kept = std::min(old_length, new_length);
    std::vector<FileMapping> moved;
    for (const auto &mapping : current.files) {
        const auto begin = std::max(mapping.begin, from), end = std::min(mapping.end, from + kept);
        if (begin >= end) continue;
        auto part = mapping;
        part.offset += begin - mapping.begin;
        part.begin = to + (begin - from);
        part.end = to + (end - from);
        moved.push_back(std::move(part));
    }
    forget(current, from, from + old_length);
    forget(current, to, to + new_length);
    for (auto &part : moved) insert(current, std::move(part));
}

long open_empty_folder(std::string path, int linux_flags) {
    constexpr unsigned char dt_dir = 4;
    std::vector<ListedEntry> dots{{".", dt_dir, listed_inode(path)}, {"..", dt_dir, listed_inode("..")}};
    return open_listed(std::move(dots), std::move(path), linux_flags, {}, true);
}

std::optional<long> open(std::string_view path, int linux_flags) {
    std::optional<std::string> contents;
    std::string name(path);
    if (path == properties::path || path == tracefs_folder) {
        // Folders an app may search, not read (0711 and root's; tracefs's by SELinux): only O_PATH opens them, and
        // EISDIR comes first for writing (open_listed), as may_open checks it before the permission.
        constexpr int access_mode = 03, o_path = 010000000;
        if ((linux_flags & access_mode) == 0 && (linux_flags & o_path) == 0) return -sys::linux_errno::eacces;
        constexpr unsigned char dt_dir = 4;
        std::vector<ListedEntry> dots{{".", dt_dir, listed_inode(name)}, {"..", dt_dir, listed_inode("..")}};
        return open_listed(std::move(dots), std::move(name), linux_flags);
    } else if (const auto property_file = properties_entry(path)) {
        contents = properties::file(*property_file);  // root's, 0444: open_written refuses writing with EACCES
        constexpr int o_creat = 0100;
        if (!contents && (linux_flags & o_creat) != 0) return -sys::linux_errno::eacces;  // the folder is root's
        if (!contents) return -sys::linux_errno::enoent;
    } else if (path == trace_marker) {
        constexpr int access_mode = 03, nonblock = 04000, directory = 040000, cloexec = 02000000;
        if (linux_flags & directory) return -sys::linux_errno::enotdir;
        if ((linux_flags & access_mode) != 01) return -sys::linux_errno::eacces;  // O_WRONLY only: 0222, no reader
        const int host = ::open("/dev/null", O_RDONLY | O_CLOEXEC);
        if (host < 0) return -sys::to_linux_errno(errno);
        auto marker = std::make_shared<TraceMarkerFile>(host, (linux_flags & nonblock) != 0);
        marker->written_path = std::move(name);
        return descriptors::add(std::move(marker), (linux_flags & cloexec) != 0);
    } else if (path == logd_socket) {
        // SELinux gives an app no open on logd's socket, only a connect and sends (logdw-test, Android 15: open for
        // writing EACCES); O_PATH asks no permission.
        constexpr int o_path = 010000000;
        if ((linux_flags & o_path) == 0) return -sys::linux_errno::eacces;
    } else if (path == "/proc/cpuinfo") {
        contents = cpuinfo();
    } else if (path == "/proc/meminfo") {
        contents = meminfo();
    } else if (path == "/linkerconfig/apex.libraries.config.txt") {
        contents = dl::apex_libraries_config();
    } else if (auto folder = served_folder(path)) {
        return open_listed(std::move(folder->second), std::move(folder->first), linux_flags);
    } else if (const auto entry = own_entry(path)) {
        name = std::format("/proc/{}/{}", ::getpid(), *entry);  // /proc/self is a link to it
        if (*entry == "map_files" || entry->starts_with("map_files/")) {
            return open_map_files(*entry, std::move(name), linux_flags);
        }
        if (*entry == "fd" || *entry == "fdinfo") return open_descriptor_folder(*entry, std::move(name), linux_flags);
        if (constexpr std::string_view fdinfo_folder = "fdinfo/"; entry->starts_with(fdinfo_folder)) {
            const auto fd = descriptor_number(entry->substr(fdinfo_folder.size()));
            contents = fd ? fdinfo(*fd) : std::nullopt;
            if (!contents) return -sys::linux_errno::enoent;  // a number that is not open has no file
        }
        if (const auto file = thread_entry(*entry)) {
            // One thread's comm, stat or status (proc_tid_base_stuff; comm is also the process directory's, the
            // main thread's). A thread that does not live has no directory: ENOENT, as for another file in it.
            const auto view = thread_view(file->first);
            const bool comm = file->second == "comm";
            if (!view || (!comm && file->second != "stat" && file->second != "status")) {
                return -sys::linux_errno::enoent;
            }
            const std::pair<std::int32_t, ThreadView> one{file->first, *view};
            contents = comm ? view->comm + "\n" : file->second == "stat" ? stat_line(one) : status(one);
            if (comm) {
                // /proc/<pid>/comm has no permission op of its own: root's 0644 refuses the app a write while the
                // process is not dumpable. task/<tid>/comm opens for its threads either way (stat_entry's granted).
                constexpr int access_mode = 03;
                if (*entry == "comm" && (linux_flags & access_mode) != 0 && dumpable() != 1) {
                    return -sys::linux_errno::eacces;
                }
                return open_written(*contents, std::move(name), linux_flags, file->first);
            }
        }
        if (ptrace_file_mode(*entry)) {
            // Root's while the process is not dumpable: generic_permission refuses the app uid, before the ptrace
            // check (an O_PATH open only names the file). Once it is dumpable the runtime serves environ and auxv;
            // the others stay absent.
            constexpr int o_path = 010000000;
            if (dumpable() != 1) {
                if ((linux_flags & o_path) == 0) return -sys::linux_errno::eacces;
                contents = std::string();
            } else if (*entry == "environ") {
                contents = environment();
            } else if (*entry == "auxv") {
                contents = auxv();
            }
        }
        if (*entry == "stat") contents = stat_line();
        if (*entry == "maps") {
            contents = maps();
            note_maps_read();
        }
        if (*entry == "smaps") contents = smaps();
        if (*entry == "cmdline") contents = cmdline();
        if (*entry == "status") contents = status();
        if (*entry == "statm") contents = statm();
    }
    if (!contents) return std::nullopt;
    return open_written(*contents, std::move(name), linux_flags, 0);
}

std::optional<long> write_comm(descriptors::Description &description, const iovec *vectors, int count) {
    auto *file = dynamic_cast<CommFile *>(&description);
    if (file == nullptr) return std::nullopt;
    if (!file->writable) return -sys::linux_errno::ebadf;
    // comm_write for each piece, as a write of a file without write_iter goes piece by piece: at most 15 bytes of it
    // name the thread, and the whole piece counts as written.
    long written = 0;
    for (int i = 0; i < count; ++i) {
        const auto *bytes = static_cast<const char *>(vectors[i].iov_base);
        const std::string_view name(bytes, std::min<std::size_t>(vectors[i].iov_len, 15));
        if (!threads::set_comm(file->tid, name)) return written > 0 ? written : -sys::linux_errno::esrch;
        written += static_cast<long>(vectors[i].iov_len);
    }
    return written;
}

std::optional<int> guest_access(const descriptors::Description &description) {
    if (dynamic_cast<const TraceMarkerFile *>(&description) != nullptr) return O_WRONLY;
    return std::nullopt;
}

/// What the links exe, cwd and root of /proc/self show: the program's file, the working directory and the root, as
/// Linux's proc_exe_link, proc_cwd_link and proc_root_link give them; nullopt for another entry.
std::optional<std::string> process_link(std::string_view entry) {
    if (entry == "cwd") return vfs::working_directory();
    if (entry == "root") return std::string("/");
    if (entry != "exe") return std::nullopt;
    auto &current = state();
    const std::lock_guard lock(current.mutex);
    if (current.executable.empty()) return std::nullopt;
    return current.executable;
}

std::optional<long> read_link(std::string_view path, char *buffer, std::size_t size) {
    const auto entry = own_entry(path);
    if (!entry) return std::nullopt;
    if (const auto target = process_link(*entry)) {
        const auto length = std::min(size, target->size());
        std::memcpy(buffer, target->data(), length);
        return static_cast<long>(length);
    }
    if (constexpr std::string_view map_files = "map_files/"; entry->starts_with(map_files)) {
        // proc_pid_readlink with the link's proc_get_link, map_files_get_link: the file's path, without a capability.
        const auto link = map_files_link(entry->substr(map_files.size()));
        if (!link) return -sys::linux_errno::enoent;
        const auto length = std::min(size, link->path.size());
        std::memcpy(buffer, link->path.data(), length);
        return static_cast<long>(length);
    }
    if (!entry->starts_with("fd/")) return std::nullopt;
    const auto digits = entry->substr(3);
    int fd = -1;
    const auto [end, error] = std::from_chars(digits.data(), digits.data() + digits.size(), fd);
    if (error != std::errc{} || end != digits.data() + digits.size() || fd < 0) return -sys::linux_errno::enoent;
    const auto target = descriptor_target(fd);
    if (!target) return -sys::linux_errno::enoent;
    const auto length = std::min(size, target->size());
    std::memcpy(buffer, target->data(), length);
    return static_cast<long>(length);
}

std::optional<int> descriptor_entry(std::string_view path) {
    const auto entry = own_entry(path);
    if (!entry || !entry->starts_with("fd/")) return std::nullopt;
    const auto digits = entry->substr(3);
    int fd = -1;
    const auto [end, error] = std::from_chars(digits.data(), digits.data() + digits.size(), fd);
    if (error != std::errc{} || end != digits.data() + digits.size() || fd < 0) return std::nullopt;
    return fd;
}

std::optional<StatEntry> stat_entry(std::string_view path, bool follow) {
    using Type = StatEntry::Type;
    // /dev/__properties__ on its tmpfs (properties.h): the folder 0711, two links (no appcompat_override folder on a
    // user build), its size tmpfs's 20 bytes per entry and two (BOGO_DIRENT_SIZE); each file 0444 with its size. Each
    // has one device and inode, which its lines in /proc/self/maps give too, as on Android, though every open of a
    // file writes its contents into a new host file: /dev's tmpfs is an anonymous device, major 0 as every tmpfs's
    // (get_anon_bdev), whose minor Linux gives in mount order and the runtime fixes; the inode is the one the folder's
    // listing gives (listed_inode).
    constexpr std::uint64_t dev_tmpfs = 5;  // 0:5 in Linux's encoding
    if (path == properties::path) {
        const auto files = properties::files().size();
        return StatEntry{Type::directory, 0711, 2, static_cast<std::int64_t>(20 * (files + 2)), false, 01, false, true,
                         0, dev_tmpfs, listed_inode(path)};
    }
    if (const auto file = properties_entry(path)) {
        const auto size = properties::size_of(*file);
        if (!size) return StatEntry{};
        return StatEntry{Type::regular, 0444, 1, static_cast<std::int64_t>(*size), false, 04, false, true, 0, dev_tmpfs,
                         listed_inode(path)};
    }
    // tracefs (init.rc mounts it at /sys/kernel/tracing with gid=3012, AID_READTRACEFS, and makes it 0755 at late-fs;
    // atrace.rc makes trace_marker 0222): every domain may search the folder and write the marker (private/domain.te:
    // debugfs_tracing_debug:dir search, debugfs_trace_marker:file w_file_perms) and get the folder's attributes, as
    // of every file system's folder (fs_type:dir getattr; public/file.te gives both types fs_type), not the marker's.
    constexpr std::uint32_t readtracefs_gid = 3012;
    if (path == tracefs_folder) return StatEntry{Type::directory, 0755, 2, 0, false, 01, false, false, readtracefs_gid};
    if (path == trace_marker) return StatEntry{Type::regular, 0222, 1, 0, false, 02, true};
    // logd's write socket, which the runtime serves to connect (sockets.h): logd.rc makes it 0222, logd's, and SELinux
    // gives an app no getattr on it [verified: logdw-test's stat line on the emulator, 2026-12-13]. Its type stays
    // unseen: stat answers EACCES.
    if (path == logd_socket) return StatEntry{Type::regular, 0222, 1, 0, false, 02, true};
    constexpr std::string_view proc = "/proc";
    if (path != proc && !path.starts_with("/proc/")) return std::nullopt;  // the host answers the other paths
    // Root's: /proc, its files of the system and the link /proc/self; generic_permission gives the app the others'
    // bits.
    const auto roots = [](Type type, std::uint32_t mode, std::uint32_t nlink) {
        return StatEntry{type, mode, nlink, 0, false, mode & 07};
    };
    // The process's own (task_dump_owner): the app's while the process is dumpable, root's else, but a folder of mode
    // exactly 0555 is the app's either way ("all per process world readable and executable directories").
    const bool dumpable_now = dumpable() == 1;
    const auto owns = [dumpable_now](Type type, std::uint32_t mode, std::uint32_t nlink, std::int64_t size = 0) {
        const bool own = dumpable_now || (type == Type::directory && mode == 0555);
        return StatEntry{type, mode, nlink, size, own, own ? (mode >> 6) & 07 : mode & 07};
    };
    const auto directory = [&owns](std::uint32_t nlink) { return owns(Type::directory, 0555, nlink); };
    // /proc: a directory. Its link count on Linux is the process count (per system, 376 on the AVD); the runtime
    // shows one process, so a small structural count, which no caller reads and the fixture does not assert.
    if (path == proc) return roots(Type::directory, 0555, 3);
    if (path == "/proc/cpuinfo" || path == "/proc/meminfo") return roots(Type::regular, 0444, 1);
    const auto entry = own_entry(path);  // the part under /proc/self/ or /proc/<pid>/, else nullopt
    if (!entry) {
        // /proc/self and /proc/<pid> themselves. /proc/self is a symlink to the pid unless followed; the process
        // directory counts two plus its subdirectories (task, fd, fdinfo, map_files, ns, net, attr) on Linux 6.6.
        if (path == "/proc/self") return follow ? directory(9) : roots(Type::symlink, 0777, 1);
        if (path == std::format("/proc/{}", ::getpid())) return directory(9);
        return StatEntry{};  // another /proc path the runtime does not serve
    }
    if (*entry == "stat" || *entry == "maps" || *entry == "smaps" || *entry == "cmdline" || *entry == "status" ||
        *entry == "statm") {
        return owns(Type::regular, 0444, 1);
    }
    if (*entry == "task") {
        long threads = 0;
        apkrt::threads::for_each([&](apkrt::threads::GuestThread &) { ++threads; });
        return directory(static_cast<std::uint32_t>(2 + std::max(threads, 1L)));  // two plus the guest's threads
    }
    if (const auto file = thread_entry(*entry)) {
        // One thread's (proc_tid_base_stuff): comm 0644, stat and status 0444, and its directory, which counts two
        // plus its subdirectories (fd, fdinfo, ns, net, attr); nothing for a thread that does not live.
        if (!apkrt::threads::comm(file->first)) return StatEntry{};
        if (file->second.empty()) return directory(7);
        if (file->second == "comm") {
            // proc_tid_comm_permission: a thread's task/<tid>/comm reads and writes for the process whoever owns it,
            // for pthread_setname_np of another thread; /proc/<pid>/comm ("comm" itself) has no such op.
            auto comm = owns(Type::regular, 0644, 1);
            if (*entry != "comm") comm.granted |= 06;
            return comm;
        }
        if (file->second == "stat" || file->second == "status") return owns(Type::regular, 0444, 1);
        return StatEntry{};
    }
    if (*entry == "exe" || *entry == "cwd" || *entry == "root") {
        return follow ? std::nullopt : std::optional(owns(Type::symlink, 0777, 1));
    }
    // map_files and fd: the owner's folders, 0500, two links as proc_pident_instantiate gives a folder, which let the
    // process in whoever owns them (proc_fd_permission); fd's size is the count of open numbers (proc_fd_getattr). A
    // link of map_files is 0400, or 0600 for a file open for writing (proc_map_files_instantiate by f_mode), size 64,
    // and refused when followed.
    if (*entry == "map_files" || *entry == "fd") {
        auto folder = owns(Type::directory, 0500, 2);
        folder.granted = 07;
        if (*entry == "fd") {
            for (int fd = 0, end = descriptors::capacity(); fd < end; ++fd) folder.size += descriptors::get(fd) ? 1 : 0;
        }
        return folder;
    }
    // fdinfo: 0555, the app's either way, and a file of it 0444 for each open number (proc_fdinfo_instantiate).
    if (*entry == "fdinfo") return directory(2);
    if (constexpr std::string_view fdinfo_folder = "fdinfo/"; entry->starts_with(fdinfo_folder)) {
        const auto fd = descriptor_number(entry->substr(fdinfo_folder.size()));
        if (!fd || !descriptors::get(*fd)) return StatEntry{};
        return owns(Type::regular, 0444, 1);
    }
    if (constexpr std::string_view map_files = "map_files/"; entry->starts_with(map_files)) {
        const auto link = map_files_link(entry->substr(map_files.size()));
        if (!link) return StatEntry{};
        if (follow) return StatEntry{Type::refused};
        return owns(Type::symlink, link->writable ? 0600u : 0400u, 1, 64);
    }
    if (entry->starts_with("fd/")) {
        if (follow) return std::nullopt;  // the host resolves a descriptor link's target; lstat names it here
        const auto fd = descriptor_entry(path);
        const auto description = fd ? descriptors::get(*fd) : nullptr;
        if (!description) return StatEntry{};
        return owns(Type::symlink, fd_link_mode(*description), 1);
    }
    // The owner's own files (environ, auxv, mem, ...): root's while the process is not dumpable, so access and open
    // answer EACCES; once it is, environ and auxv are served and the rest is absent, as the runtime has no contents.
    if (const auto mode = ptrace_file_mode(*entry)) {
        if (!dumpable_now) return owns(Type::regular, *mode, 1);
        if (*entry == "environ" || *entry == "auxv") return owns(Type::regular, *mode, 1);
        return StatEntry{};
    }
    return StatEntry{};  // an entry under the process directory the runtime does not serve
}

std::optional<std::string> symlink_path(std::string_view path) {
    const auto entry = own_entry(path);
    if (!entry) return std::nullopt;
    return process_link(*entry);  // exe, cwd, root; nullopt for fd/<n> and the other entries
}

long sysinfo(std::uint64_t address) {
    // Linux's struct sysinfo on 64 bits, as do_sysinfo fills it: memory in bytes (mem_unit 1), as /proc/meminfo has
    // it, the loads in 1/65536 (SI_LOAD_SHIFT), the time since boot (CLOCK_BOOTTIME: Darwin's CLOCK_MONOTONIC counts
    // the time asleep too), and the threads, here the process's.
    struct LinuxSysinfo {
        std::int64_t uptime;
        std::uint64_t loads[3];
        std::uint64_t totalram, freeram, sharedram, bufferram, totalswap, freeswap;
        std::uint16_t procs, pad;
        std::uint64_t totalhigh, freehigh;
        std::uint32_t mem_unit;
        char rest[4];
    };
    static_assert(sizeof(LinuxSysinfo) == 112 && offsetof(LinuxSysinfo, totalhigh) == 88 &&
                  offsetof(LinuxSysinfo, mem_unit) == 104);
    if (address == 0) return -sys::linux_errno::efault;
    LinuxSysinfo info{};
    const auto host = memory();
    info.totalram = host.total;
    info.freeram = host.free;
    info.mem_unit = 1;
    timespec now{};
    ::clock_gettime(CLOCK_MONOTONIC, &now);
    info.uptime = now.tv_sec;
    double loads[3] = {};
    if (::getloadavg(loads, 3) == 3) {
        for (std::size_t index = 0; index < 3; ++index) {
            info.loads[index] = static_cast<std::uint64_t>(loads[index] * 65536);
        }
    }
    thread_act_array_t threads = nullptr;
    mach_msg_type_number_t thread_count = 0;
    if (::task_threads(mach_task_self(), &threads, &thread_count) == KERN_SUCCESS) {
        for (mach_msg_type_number_t index = 0; index < thread_count; ++index) {
            ::mach_port_deallocate(mach_task_self(), threads[index]);
        }
        ::vm_deallocate(mach_task_self(), reinterpret_cast<vm_address_t>(threads), thread_count * sizeof *threads);
    }
    info.procs = static_cast<std::uint16_t>(std::clamp<mach_msg_type_number_t>(thread_count, 1, 0xffff));
    std::memcpy(sys::as_pointer<void>(address), &info, sizeof info);
    return 0;
}

std::uint64_t segment_file_end(std::uint64_t offset, std::uint64_t file_size, std::uint64_t begin,
                               std::uint64_t granule) {
    const std::uint64_t file_length = (offset & (granule - 1)) + file_size;
    return file_length == 0 ? begin : (begin + file_length + granule - 1) & ~(granule - 1);
}

}  // namespace apkrt::proc

namespace apkrt {

std::vector<std::uint32_t> app_groups() {
    std::vector<std::uint32_t> groups;
    if (sockets::internet()) groups.push_back(inet_gid);
    groups.insert(groups.end(), {everybody_gid, app_cache_gid, app_shared_gid});
    return groups;
}

}  // namespace apkrt
