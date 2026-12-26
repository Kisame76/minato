#include "signals.h"

#include "APKRuntime/apkrt.h"
#include "crash_report.h"
#include "islands.h"
#include "memory_watermark.h"
#include "process_exit.h"
#include "sockets.h"
#include "threads.h"

#include <fcntl.h>
#include <mach/mach.h>
#include <os/os_sync_wait_on_address.h>
#include <signal.h>
#include <sys/event.h>
#include <sys/ucontext.h>
#include <unistd.h>

#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <mutex>
#include <optional>
#include <thread>
#include <vector>

namespace apkrt::signals {
namespace {

// sa_flags (include/uapi/asm-generic/signal.h).
constexpr std::uint64_t sa_siginfo = 0x4;
constexpr std::uint64_t sa_onstack = 0x0800'0000;
constexpr std::uint64_t sa_restart = 0x1000'0000;
constexpr std::uint64_t sa_nodefer = 0x4000'0000;
constexpr std::uint64_t sa_resethand = 0x8000'0000;
constexpr std::uint64_t sa_restorer = 0x0400'0000;
constexpr std::uint64_t sig_dfl = 0;
constexpr std::uint64_t sig_ign = 1;

// Linux signal numbers used here.
constexpr int sigill = 4, sigtrap = 5, sigbus = 7, sigfpe = 8, sigkill = 9, sigsegv = 11, sigchld = 17,
              sigcont = 18, sigstop = 19, sigtstp = 20, sigttin = 21, sigttou = 22, sigurg = 23, sigwinch = 28,
              sigsys = 31;
constexpr std::uint64_t unblockable = bit(sigkill) | bit(sigstop);
constexpr std::uint64_t synchronous = bit(sigsegv) | bit(sigbus) | bit(sigill) | bit(sigtrap) | bit(sigfpe) | bit(sigsys);

// The Linux rt_sigframe on arm64 (arch/arm64/kernel/signal.c): siginfo, then the ucontext with
// struct sigcontext, whose __reserved area holds the FPSIMD and ESR records.
struct LinuxUcontext {
    std::uint64_t flags;
    std::uint64_t link;
    LinuxStack stack;
    std::uint64_t sigmask;
    std::uint8_t unused[120];  // sigset_t has room for 1024 signals
    std::uint64_t padding;
    std::uint64_t fault_address;  // struct sigcontext, 16-byte aligned
    std::uint64_t regs[31];
    std::uint64_t sp;
    std::uint64_t pc;
    std::uint64_t pstate;
    std::uint64_t padding2;
    std::uint8_t reserved[4096];
};
static_assert(offsetof(LinuxUcontext, fault_address) == 176 && offsetof(LinuxUcontext, reserved) == 464);
static_assert(sizeof(LinuxUcontext) == 4560);

struct LinuxSigframe {
    LinuxSiginfo info;
    LinuxUcontext uc;
};
static_assert(sizeof(LinuxSigframe) == 4688 && sizeof(LinuxSigframe) % 16 == 0);

constexpr std::uint32_t fpsimd_magic = 0x4650'8001;
constexpr std::uint32_t esr_magic = 0x4553'5201;

struct RecordHeader {
    std::uint32_t magic;
    std::uint32_t size;
};

struct FpsimdRecord {
    RecordHeader head;
    std::uint32_t fpsr;
    std::uint32_t fpcr;
    __uint128_t v[32];
};
static_assert(sizeof(FpsimdRecord) == 528);

struct EsrRecord {
    RecordHeader head;
    std::uint64_t esr;
};

/// What a fault reports beyond siginfo: the fault address and the exception syndrome.
struct Fault {
    std::uint64_t address;
    std::uint64_t esr;
};

// --- Dispositions ------------------------------------------------------------------------------------
//
// Changed by rt_sigaction on any thread, read by signal handlers: a spin lock, which a handler can
// wait for, because the thread it interrupted never holds it (that thread is in the runtime then,
// and handlers leave such a thread alone).

std::atomic_flag actions_lock = ATOMIC_FLAG_INIT;
LinuxSigaction actions[signal_count + 1] = {};
std::atomic<std::uint64_t> default_restorer{0};

// Linux's shared_pending: a signal sent to the process that every thread blocks waits here, for a thread's
// sigtimedwait (take) or for the first thread that unblocks it (claim_process_signals). Senders hold its lock
// while they look at the masks, and a thread looks here after it changed its mask: none of them misses the other.
ThreadSignals process_signals;

class SpinLock {
public:
    explicit SpinLock(std::atomic_flag &flag) : flag_(flag) {
        while (flag_.test_and_set(std::memory_order_acquire)) {
        }
    }
    ~SpinLock() { flag_.clear(std::memory_order_release); }
    SpinLock(const SpinLock &) = delete;
    SpinLock &operator=(const SpinLock &) = delete;

private:
    std::atomic_flag &flag_;
};

/// Linux's default actions: these do nothing, the stop signals do nothing here either (no job
/// control on iOS), everything else ends the process.
bool ignored_by_default(int signal) {
    return signal == sigchld || signal == sigcont || signal == sigurg || signal == sigwinch || signal == sigstop ||
           signal == sigtstp || signal == sigttin || signal == sigttou;
}

bool ignored(const LinuxSigaction &action, int signal) {
    return action.handler == sig_ign || (action.handler == sig_dfl && ignored_by_default(signal));
}

// --- Host side --------------------------------------------------------------------------------------

/// Darwin's number for a Linux signal, or 0 when Darwin has no such signal.
int to_darwin_signal(int signal) {
    switch (signal) {
        case 1: return SIGHUP;
        case 2: return SIGINT;
        case 3: return SIGQUIT;
        case 4: return SIGILL;
        case 5: return SIGTRAP;
        case 6: return SIGABRT;
        case 7: return SIGBUS;
        case 8: return SIGFPE;
        case 9: return SIGKILL;
        case 10: return SIGUSR1;
        case 11: return SIGSEGV;
        case 12: return SIGUSR2;
        case 13: return SIGPIPE;
        case 14: return SIGALRM;
        case 15: return SIGTERM;
        case 24: return SIGXCPU;
        case 25: return SIGXFSZ;
        case 26: return SIGVTALRM;
        case 27: return SIGPROF;
        case 29: return SIGIO;
        case 31: return SIGSYS;
        default: return 0;  // no host signal, or one whose default action is not to end the process
    }
}

void note_death_for_handed(int signal);

/// Ends the process by `signal`, as Linux does when its default action applies: by the host's
/// signal of the same meaning, else with the shell's exit status for it. From a signal handler: the
/// raised signal arrives when the handler returns.
void die_by(int signal) {
    note_death_for_handed(signal);
    const int darwin = to_darwin_signal(signal);
    if (darwin == 0) process::exit_by_signal(signal);
    process::report_death_by(signal);
    struct sigaction default_action {};
    default_action.sa_handler = SIG_DFL;
    ::sigaction(darwin, &default_action, nullptr);
    sigset_t set;
    sigemptyset(&set);
    sigaddset(&set, darwin);
    ::pthread_sigmask(SIG_UNBLOCK, &set, nullptr);
    ::pthread_kill(::pthread_self(), darwin);
}

std::once_flag installed;
pthread_key_t request_key;  // the context a thread asked to resume, until its signal arrives
constexpr int fault_signals[] = {SIGSEGV, SIGBUS, SIGILL, SIGTRAP, SIGFPE};
struct sigaction previous_fault_actions[std::size(fault_signals)];

thread_local ThreadSignals host_thread_signals;  // for threads without a guest thread (tests)

// --- Fault diagnostic (ADR-0032 decision 8) -------------------------------------------------------
//
// MINATO_FAULT_LOG logs one line for each synchronous fault the runtime hands to a GUEST handler -- the app's own
// crash handler (Unity, Crashlytics, Breakpad). Such a handler may end the process itself (_exit/kill), so the
// runtime's exit path writes no status and the app shows "ended without a status"; the line names the fault so the
// crash can name itself. On by default in a Debug build (no NDEBUG), off in Release; MINATO_FAULT_LOG=0/1 overrides
// (install_handlers). The byte-compared fixtures run with it set to 0 (tools/run-fixture.cmake), so they are unchanged.
// crash::write_fault_line is async-signal-safe (one write(), the lock-free module registry), so the handler path stays
// safe; at most 8 lines per process, so ART's implicit null checks (skipped below) or a fault storm cannot flood it.
bool fault_log_enabled = false;
std::uint64_t fault_log_page_size = 16384;  // getpagesize() at install; ART's zero-page null checks fault in [0, page)
std::atomic<int> fault_log_count{0};

/// The synchronous/fatal signals the diagnostic reports: the ones a native crash reporter catches.
bool fault_log_class(int signal) {
    return signal == sigsegv || signal == sigbus || signal == sigill || signal == sigfpe || signal == sigtrap ||
           signal == 6 /* SIGABRT */;
}

/// Whether a hardware fault is an implicit null check ART's fault manager recovers (the select decode, patch 0006): a
/// SEGV_MAPERR in the zero page [0, page). Skipped, or ART's hundreds of null checks would spend the 8-line budget
/// before the app's real fault. (A genuine zero-page null dereference in the app's own code is skipped with them; a
/// stack-overflow guard-page fault and, once the decode is unconditional, the heap-window guard page are not -- both
/// rarer, and the budget bounds a storm.)
bool art_null_check(int signal, int code, std::uint64_t address) {
    return signal == sigsegv && code == 1 /* SEGV_MAPERR */ && address < fault_log_page_size;
}

/// Logs one line for a fault about to reach a guest handler, under MINATO_FAULT_LOG and the 8-line budget; `hardware`
/// marks the synchronous-fault path, where ART's implicit null checks are skipped. Async-signal-safe.
void log_fault_to_handler(int signal, int code, std::uint64_t address, std::uint64_t pc, bool hardware) {
    if (!fault_log_enabled || !fault_log_class(signal)) return;
    if (hardware && art_null_check(signal, code, address)) return;
    if (fault_log_count.load(std::memory_order_relaxed) >= 8) return;
    fault_log_count.fetch_add(1, std::memory_order_relaxed);
    crash::write_fault_line(STDERR_FILENO, signal, code, address, pc);
}

// --- Fault site (a guest's fatal SIGSEGV or SIGBUS in a converted library) -------------------------------------------
//
// One line per process, with write(2) right before die_by, so it is out before the signal ends the process: the
// library's role, pc's and lr's offsets, far, x18, the registers that hold 0 or far, the rewritten words on pc's page
// and the faulting word's form (crash_report.h write_fault_site_line). Only in a real session: the host sets
// MINATO_LOADER_LOG for one (RuntimeSession.swift, before apkrt_session_begin and so before the first guest thread,
// which installs the handlers); the fixture harness and the unit tests do not, so their output stays as it is.
bool fault_site_enabled = false;
std::atomic<bool> fault_site_written{false};

/// The words on pc's page that branch (B or BL) into a converter's stub area: the words the converter rewrote into a
/// branch to an x18 island, an svc veneer or an entry hook. -1 when pc's word could not be read: its page is not
/// mapped. A page is mapped whole, so once pc's word reads the scan reads the page directly. Async-signal-safe: the
/// lock-free container list (islands::container_at).
int rewritten_words_on_page(std::uint64_t pc, bool pc_readable) {
    if (!pc_readable) return -1;
    const std::uint64_t page = fault_log_page_size;
    const std::uint64_t start = pc & ~(page - 1);
    int count = 0;
    for (std::uint64_t address = start; address < start + page; address += 4) {
        const std::uint32_t word = *reinterpret_cast<const volatile std::uint32_t *>(address);
        if ((word & 0x7C00'0000u) != 0x1400'0000u) continue;  // B or BL imm26
        const std::uint64_t imm26 = word & 0x03FF'FFFFu;
        const auto offset = static_cast<std::int64_t>((imm26 ^ 0x0200'0000u) - 0x0200'0000u) * 4;
        if (islands::container_at(address + static_cast<std::uint64_t>(offset)) != nullptr) ++count;
    }
    return count;
}

/// The guest's x18 at `context` as setup_frame resolves it: a (c)-renamed range's register, else TSD slot 11 (which
/// islands::leave has set for a fault inside an island); whether it came from the rename register.
std::uint64_t guest_x18_at(const GuestContext &context, bool &renamed) {
    if (const auto reg = islands::c_range_register(context.pc)) {
        renamed = true;
        return context.x[*reg];
    }
    renamed = false;
    return apkrt_get_guest_x18();
}

/// The words of a converted library's r-x runs that branch (B or BL) into its own stub area: every word its converter
/// rewrote into a branch to an x18 island, an svc veneer or an entry hook, in the whole library. -1 for a container
/// without runs (converted before version 3). The loader mapped every run, so the scan reads them directly; once per
/// process, on the way to dying (~25 ms for 100 MiB of code). Async-signal-safe.
long rewritten_words_in_library(const islands::Container &container) {
    const apk_container_info &info = *container.info;
    if (info.version < 3 || info.run_count == 0) return -1;  // runs came with version 3 (container_format.h)
    const std::uint64_t stubs = container.header + info.stubs;
    const std::uint64_t bias = container.header + info.image_offset - info.min_vaddr;
    const auto *runs = reinterpret_cast<const apk_run *>(container.header + info.runs);
    long count = 0;
    for (std::uint32_t index = 0; index < info.run_count; ++index) {
        if ((runs[index].flags & APK_RUN_WRITABLE) != 0) continue;
        for (std::uint64_t address = bias + runs[index].start; address < bias + runs[index].end; address += 4) {
            const std::uint32_t word = *reinterpret_cast<const volatile std::uint32_t *>(address);
            if ((word & 0x7C00'0000u) != 0x1400'0000u) continue;  // B or BL imm26
            const std::uint64_t imm26 = word & 0x03FF'FFFFu;
            const auto offset = static_cast<std::int64_t>((imm26 ^ 0x0200'0000u) - 0x0200'0000u) * 4;
            if (address + static_cast<std::uint64_t>(offset) - stubs < info.stubs_size) ++count;
        }
    }
    return count;
}

/// The fault-history line right after the fault-site line (crash_report.h write_fault_history_line): what the
/// converter rewrote in the faulting library, what the process did with its file and its APKs, and the faulting
/// thread's last syscalls before `upto` (its history's count at the fault). On the faulting thread.
void write_fault_history(std::uint64_t pc, std::uint64_t upto) {
    crash::FaultHistory fault;
    fault.pc = pc;
    if (const islands::Container *container = islands::image_container_at(pc); container != nullptr) {
        const apk_container_info &info = *container->info;
        fault.sites_known = true;
        fault.x18_islands = info.island_count;
        fault.thread_pointer_reads = info.thread_pointer_reads;
        fault.thread_pointer_writes = info.thread_pointer_writes;
        fault.syscalls = info.syscalls;
        fault.entry_hooks = info.version >= APK_CONTAINER_ENTRY_HOOKS_VERSION ? info.entry_hook_count : 0;
        fault.branch_words = rewritten_words_in_library(*container);
    }
    if (const threads::GuestThread *thread = threads::current(); thread != nullptr) {
        fault.history = &thread->history;
        fault.upto = upto;
    }
    crash::write_fault_history_line(STDERR_FILENO, fault);
}

/// The thread's syscall history count now: what a fault's line shows the events up to.
std::uint64_t history_now() {
    const threads::GuestThread *thread = threads::current();
    return thread != nullptr ? thread->history.count : 0;
}

/// The fault-site line for a guest's fatal SIGSEGV or SIGBUS, once per process, in a real session only, and the
/// fault-history line after it. `guest_x18` and `renamed`: the guest's x18 when the fault came (guest_x18_at then);
/// `history_upto`: the thread's syscall history count then.
void write_fault_site(int signal, std::uint64_t address, const GuestContext &context, std::uint64_t guest_x18,
                      bool renamed, std::uint64_t history_upto) {
    if (!fault_site_enabled || (signal != sigsegv && signal != sigbus)) return;
    if (fault_site_written.exchange(true)) return;
    crash::FaultSite site;
    site.signal = signal;
    site.pc = context.pc;
    site.lr = context.x[30];
    site.far = address;
    for (std::size_t index = 0; index < std::size(site.registers); ++index) site.registers[index] = context.x[index];
    std::uint32_t word = 0;
    vm_size_t read = 0;
    site.instruction_read = ::vm_read_overwrite(::mach_task_self(), static_cast<vm_address_t>(context.pc), sizeof word,
                                                reinterpret_cast<vm_address_t>(&word), &read) == KERN_SUCCESS &&
                            read == sizeof word;
    site.instruction = word;
    site.rewritten_words = rewritten_words_on_page(context.pc, site.instruction_read);
    site.guest_x18 = guest_x18;
    site.guest_x18_renamed = renamed;
    site.sp = context.sp;
    // The address space now, for a fault that a reservation which did not fit could explain: the mem line's walk,
    // which allocates and locks nothing (task_info and vm_region_recurse_64 only; ~4-7 ms at 3000 regions on the Mac),
    // once per process on its way to dying. A held fault's line is written at the death, shortly after the fault.
    const memory::Instrument space = memory::sample_instrument();
    site.virtual_size = space.virtual_size;
    site.largest_hole = space.largest_hole;
    site.pid = ::getpid();
    site.last_tid = threads::last_tid();
    crash::heap_window(site.heap_window_base, site.heap_window_size);
    // The stack sp is on: the main stack, else this thread's as its bionic attr gives it (this is the faulting thread,
    // also for a held fault's line, so its guest thread pointer is the one in TSD slot 6).
    crash::main_stack(site.main_stack_low, site.main_stack_high, site.main_stack_guard);
    crash::guest_thread_stack(reinterpret_cast<std::uint64_t>(apkrt_get_guest_tls()), site.thread_stack_base,
                              site.thread_stack_size, site.thread_stack_guard);
    crash::write_fault_site_line(STDERR_FILENO, site);
    write_fault_history(context.pc, history_upto);
}

// An app's own crash handler (an engine's, a crash-reporting SDK's) takes the fault first and ends the process its own
// way. When it restores the old action and returns, the load faults again and the fatal path writes the line. When it
// raises the signal again (blocked in the handler, it arrives at the return), calls abort() or faults itself, the
// process dies of that and not of the fault: the thread holds the fault it handed over (ThreadSignals::HeldFault)
// until the handler has returned, and a death before then writes the held fault's line. A handler that recovers (ART's
// implicit checks, a runtime that turns the fault into an exception) returns: rt_sigreturn marks the hold returned and
// deliver_pending drops it, so a later death writes no line for it. Not covered: a handler that leaves by siglongjmp
// (the hold stays, and a later death of the thread by a signal names it) and one that ends with _exit (no signal).

// --- Abort site (a guest's death by SIGABRT) ------------------------------------------------------------------------
//
// One line per process, in a real session only (fault_site_enabled's flag), right before die_by: abort() names nothing
// on its own, and an engine's std::terminate or a library's assert dies of it with its reason in bionic's abort message
// or on stderr, which the session's log may not show (crash_report.h write_abort_site_line).
std::atomic<bool> abort_site_written{false};

void write_abort_site(const GuestContext &context) {
    if (!fault_site_enabled || abort_site_written.exchange(true)) return;
    char output[256];
    crash::AbortSite site;
    site.pc = context.pc;
    site.fp = context.x[29];
    site.output_length = process::last_output_line(output, sizeof output);
    site.output = site.output_length > 0 ? output : nullptr;
    crash::write_abort_site_line(STDERR_FILENO, site);
}

// --- Fault way back (how a fault came back from the app's own handler) ----------------------------------------------
//
// In a real session (fault_site_enabled's flag), the way back of each fault the runtime hands to a guest handler, as a
// fault-back line of numbers only (crash_report.h write_fault_back_line): rt_sigreturn of the handler's frame, to the
// faulting pc or elsewhere; a syscall of the thread outside the handler's stack (the handler left by siglongjmp or a
// throw); the same fault at the same pc again right after a return to it (no syscall between), counted, with a line at
// 1, 10, 100, ... of them; a fault the handler takes itself; an end in the handler (exit, exit_group, a death by a
// signal) or a death right after a return to the faulting pc. ART's implicit null checks are left out, as the fault
// log leaves them out, and at most 16 lines are written per process, so a fault storm cannot flood the log. Each
// thread keeps its own fault (ThreadSignals::handed); `handed_waiting` counts the threads whose handler has not come
// back, so that a syscall of a process without one costs one load.
std::atomic<std::uint32_t> handed_number{0};
std::atomic<int> handed_lines{0};
std::atomic<int> handed_waiting{0};
constexpr int handed_line_budget = 16;

void write_handed(const ThreadSignals::HandedFault &handed, crash::FaultBackHow how, std::int64_t value) {
    if (handed_lines.fetch_add(1, std::memory_order_relaxed) >= handed_line_budget) return;
    crash::FaultBack back;
    back.number = handed.number;
    back.signal = handed.signal;
    back.code = handed.code;
    back.how = how;
    back.value = value;
    back.syscalls = handed.syscalls;
    crash::write_fault_back_line(STDERR_FILENO, back);
}

/// The handler's fault came back, or the thread ends: no longer waited for.
void settle_handed(ThreadSignals::HandedFault &handed) {
    if (!handed.active) return;
    handed.active = false;
    handed_waiting.fetch_sub(1, std::memory_order_relaxed);
    // The thread's calls are its own again (crash_report.h SyscallHistory).
    if (threads::GuestThread *thread = threads::current(); thread != nullptr) thread->history.in_handler = false;
}

bool power_of_ten(std::uint32_t value) {
    std::uint32_t power = 1;
    while (power < value && power <= std::numeric_limits<std::uint32_t>::max() / 10) power *= 10;
    return power == value;
}

/// Whether the thread's latest way back was a return to the faulting pc with no syscall since: what comes now
/// follows from that return.
bool right_after_return(const ThreadSignals::HandedFault &handed) {
    return !handed.active && handed.returned_same && history_now() == handed.returned_at;
}

/// A fault about to reach a guest handler (handle_fault, before setup_frame): the same fault right after a return to
/// it, a fault of the handler itself (it reaches a handler again), or a new one.
void hand_fault(ThreadSignals &state, int signal, std::int32_t code, std::uint64_t address, std::uint64_t pc) {
    if (!fault_site_enabled || art_null_check(signal, code, address)) return;
    auto &handed = state.handed;
    if (handed.active) {
        write_handed(handed, crash::FaultBackHow::faulted_in_handler, signal);
        settle_handed(handed);
    } else if (right_after_return(handed) && handed.pc == pc && handed.signal == signal && handed.code == code) {
        ++handed.refaults;
        if (power_of_ten(handed.refaults)) write_handed(handed, crash::FaultBackHow::refault, handed.refaults);
        handed.syscalls = 0;
        handed.active = true;
        handed_waiting.fetch_add(1, std::memory_order_relaxed);
        // The same fault: the history keeps what the process had done when it first went to the handler.
        if (threads::GuestThread *thread = threads::current(); thread != nullptr) thread->history.in_handler = true;
        return;
    }
    handed = {};
    handed.number = handed_number.fetch_add(1, std::memory_order_relaxed) + 1;
    handed.signal = signal;
    handed.code = code;
    handed.pc = pc;
    handed.active = true;
    handed_waiting.fetch_add(1, std::memory_order_relaxed);
    // From here on the handler's calls are counted and kept out of the thread's history, so its fault-history line
    // shows the calls that led up to the fault and what the process had done then (crash_report.h SyscallHistory).
    if (threads::GuestThread *thread = threads::current(); thread != nullptr) {
        thread->history.hand_over = crash::hand_over_state(pc, thread->history.count);
        thread->history.handler_calls = 0;
        thread->history.in_handler = true;
    }
}

/// After setup_frame: where the handler's frame is, and so its stack, the alternate one when the frame lies on it.
void handed_frame(ThreadSignals &state, std::uint64_t frame, const LinuxStack &alternate) {
    auto &handed = state.handed;
    if (!handed.active) return;
    handed.frame = frame;
    const bool on_alternate = (alternate.flags & ss_disable) == 0 && frame >= alternate.sp &&
                              frame - alternate.sp <= alternate.size;
    handed.stack_low = on_alternate ? alternate.sp : 0;
}

/// rt_sigreturn read the handler's frame back: the frame's pc against the fault's. A return to the faulting pc writes
/// its line once, not again for the returns of the refaults that may follow.
void handed_returned(ThreadSignals &state, std::uint64_t pc) {
    auto &handed = state.handed;
    settle_handed(handed);
    handed.returned_at = history_now();
    if (pc == handed.pc) {
        if (!handed.returned_same) write_handed(handed, crash::FaultBackHow::returned, 0);
        handed.returned_same = true;
        return;
    }
    handed.returned_same = false;
    write_handed(handed, crash::FaultBackHow::returned, static_cast<std::int64_t>(pc - handed.pc));
}

/// die_by: a death in the handler, or right after a return to the faulting pc.
void note_death_for_handed(int signal) {
    if (!fault_site_enabled) return;
    auto &handed = current().handed;
    if (handed.active) {
        write_handed(handed, crash::FaultBackHow::died_in_handler, signal);
        settle_handed(handed);
    } else if (right_after_return(handed)) {
        write_handed(handed, crash::FaultBackHow::died_after_return, signal);
        handed.returned_same = false;
    }
}

/// The held fault's line, when the thread holds one; whether it does.
bool write_held_fault_site(const ThreadSignals &state) {
    const auto &held = state.held_fault;
    if (!held.held) return false;
    write_fault_site(held.signal, held.address, held.context, held.guest_x18, held.guest_x18_renamed,
                     held.history_upto);
    return true;
}

// --- Pending signals -----------------------------------------------------------------------------

bool is_real_time(int signal) {
    return signal >= 32;
}

/// Adds a signal to the thread's pending ones. Standard signals do not queue; real-time ones do,
/// up to the queue's size (then EAGAIN, as Linux answers at its RLIMIT_SIGPENDING). A POSIX timer's
/// signal (`timer`, its id) has an entry of its own, standard or real-time, as Linux queues a timer's
/// preallocated sigqueue whatever else of the signal waits; a standard signal sent while one of its kind is
/// pending, a timer's too, is dropped (legacy_queue). One `moved` from the process's pending signals is not: it
/// was pending in a set of its own.
long enqueue_locked(ThreadSignals &state, int signal, const LinuxSiginfo &info, std::int32_t timer = -1,
                    bool moved = false) {
    if (is_real_time(signal) || timer >= 0) {
        if (state.queued == ThreadSignals::queue_capacity) return -11;  // EAGAIN
        state.queue[state.queued++] = {signal, info, timer};
    } else if (((moved ? state.with_info : state.pending.load()) & bit(signal)) == 0) {
        state.info[signal] = info;
        state.with_info |= bit(signal);
    }
    state.pending.fetch_or(bit(signal));
    return 0;
}

long enqueue(ThreadSignals &state, int signal, const LinuxSiginfo &info, std::int32_t timer = -1,
             bool moved = false) {
    const SpinLock lock(state.lock);
    return enqueue_locked(state, signal, info, timer, moved);
}

bool in_queue(const ThreadSignals &state, int signal) {
    for (int index = 0; index < state.queued; ++index) {
        if (state.queue[index].signal == signal) return true;
    }
    return false;
}

/// The next signal among `allowed` as Linux picks it: synchronous ones first, then the lowest.
int next_signal(std::uint64_t candidates) {
    if (candidates == 0) return 0;
    const auto first = (candidates & synchronous) != 0 ? (candidates & synchronous) : candidates;
    return __builtin_ctzll(first) + 1;
}

/// Takes the next pending signal among `allowed`: of a standard signal the one info[] holds first, then the timers'
/// entries in order; `timer` is the POSIX timer whose entry it was, or -1.
bool take_locked(ThreadSignals &state, std::uint64_t allowed, int &signal, LinuxSiginfo &info, std::int32_t &timer) {
    timer = -1;
    signal = next_signal(state.pending.load() & allowed);
    if (signal == 0) return false;
    if ((state.with_info & bit(signal)) != 0) {
        info = state.info[signal];
        state.with_info &= ~bit(signal);
        if (!in_queue(state, signal)) state.pending.fetch_and(~bit(signal));
        return true;
    }
    int index = 0;
    while (index < state.queued && state.queue[index].signal != signal) ++index;
    if (index == state.queued) {  // cannot happen: the bit is set only while info[] or the queue has one
        state.pending.fetch_and(~bit(signal));
        return false;
    }
    info = state.queue[index].info;
    timer = state.queue[index].timer;
    for (int next = index + 1; next < state.queued; ++next) state.queue[next - 1] = state.queue[next];
    --state.queued;
    if (!in_queue(state, signal)) state.pending.fetch_and(~bit(signal));
    return true;
}

/// Drops every pending `signal` of `state`, with the POSIX timers whose entries went into `timers`.
void drop_locked(ThreadSignals &state, int signal, std::vector<std::int32_t> &timers) {
    int kept = 0;
    for (int index = 0; index < state.queued; ++index) {
        if (state.queue[index].signal != signal) {
            state.queue[kept++] = state.queue[index];
        } else if (state.queue[index].timer >= 0) {
            timers.push_back(state.queue[index].timer);
        }
    }
    state.queued = kept;
    state.with_info &= ~bit(signal);
    state.pending.fetch_and(~bit(signal));
}

// --- Delivery -----------------------------------------------------------------------------------------

/// The bounds [low, high) of the mapping that holds `address` (the thread's own stack), or 0 and all ones when it
/// cannot be read. A Mach call and the VM map's lock: for a refused clone (in_handler), never in delivery.
void mapping_bounds(std::uint64_t address, std::uint64_t &low, std::uint64_t &high) {
    low = 0;
    high = std::numeric_limits<std::uint64_t>::max();
    vm_address_t region = static_cast<vm_address_t>(address);
    vm_size_t size = 0;
    vm_region_basic_info_data_64_t info{};
    mach_msg_type_number_t count = VM_REGION_BASIC_INFO_COUNT_64;
    mach_port_t object = MACH_PORT_NULL;
    // vm_region_64 gives the region at or above the address: it holds the address only when it starts at or below it.
    if (::vm_region_64(::mach_task_self(), &region, &size, VM_REGION_BASIC_INFO_64,
                       reinterpret_cast<vm_region_info_t>(&info), &count, &object) != KERN_SUCCESS ||
        region > address || address - region >= size) {
        return;
    }
    low = region;
    high = region + size;
}

/// A new handler frame `added` (setup_frame), for in_handler. An older frame on the same stack (the same alternate
/// stack, or both on the thread's own stack) is gone when the new frame lies at or above it, which overwrites it, or
/// when the new signal interrupts an sp above it, at `interrupted_sp`: its handler was left by siglongjmp. (A switch to
/// the alternate stack puts the new frame at its top, so every older frame there goes.) At a handler's entry sp is its
/// frame, which a second signal delivered in the same round (deliver_pending) interrupts: that frame stays. Frames on
/// another stack stay (a handler on the thread's stack, one on the alternate stack above it, a third that interrupts
/// the second). When the record is full, the oldest goes.
void push_handler_frame(ThreadSignals &state, std::uint64_t interrupted_sp, const ThreadSignals::HandlerFrame &added) {
    int kept = 0;
    for (int index = 0; index < state.handler_frame_count; ++index) {
        const auto &each = state.handler_frames[index];
        const bool same_stack =
            each.alternate_low == added.alternate_low && each.alternate_high == added.alternate_high;
        const bool gone = same_stack && (each.frame <= added.frame || interrupted_sp > each.frame);
        if (!gone) state.handler_frames[kept++] = each;
    }
    if (kept == ThreadSignals::handler_frame_capacity) {
        for (int index = 1; index < kept; ++index) state.handler_frames[index - 1] = state.handler_frames[index];
        --kept;
    }
    state.handler_frames[kept++] = added;
    state.handler_frame_count = kept;
}

/// rt_sigreturn read the handler frame at `frame` back: it and every handler frame set up after it are gone.
void pop_handler_frame(ThreadSignals &state, std::uint64_t frame) {
    for (int index = state.handler_frame_count - 1; index >= 0; --index) {
        if (state.handler_frames[index].frame == frame) {
            state.handler_frame_count = index;
            return;
        }
    }
}

/// Builds the Linux signal frame on the guest's stack, or its alternate stack, and turns `context`
/// into the handler's entry, as the kernel's setup_rt_frame does.
void setup_frame(ThreadSignals &state, int signal, const LinuxSiginfo &info, const LinuxSigaction &action,
                 GuestContext &context, const Fault *fault) {
    // A thread stopped inside an x18 island goes back to a guest state before anything reads it
    // (ADR-0020 X4): the frame would overwrite the red zone the island saved its registers in.
    if (std::uint64_t x18 = apkrt_get_guest_x18(); islands::leave(context, x18)) apkrt_set_guest_x18(x18);
    const auto alternate = state.alternate_stack;
    const bool alternate_usable = (alternate.flags & ss_disable) == 0 && alternate.size != 0;
    const bool on_alternate =
        alternate_usable && context.sp > alternate.sp && context.sp - alternate.sp <= alternate.size;
    std::uint64_t top = context.sp;
    const bool switch_stack = (action.flags & sa_onstack) != 0 && alternate_usable && !on_alternate;
    if (switch_stack) top = alternate.sp + alternate.size;

    const auto record = (top - 16) & ~std::uint64_t{15};  // struct frame_record: fp, lr
    const auto frame_address = record - sizeof(LinuxSigframe);
    auto *frame = reinterpret_cast<LinuxSigframe *>(frame_address);
    std::memset(frame, 0, sizeof *frame);
    if (action.flags & sa_siginfo) frame->info = info;
    auto &uc = frame->uc;
    uc.stack = alternate;
    uc.sigmask = state.frame_mask_set ? state.frame_mask : state.mask.load();
    state.frame_mask_set = false;
    uc.fault_address = fault != nullptr ? fault->address : 0;
    std::memcpy(uc.regs, context.x, sizeof uc.regs);
    // Inside a (c)-renamed range the guest x18 lives in the rename register of the saved context, not in slot 11
    // (ADR-0020 must-have 6); otherwise XNU clears the register itself and the guest's x18 is in slot 11.
    if (const auto reg = islands::c_range_register(context.pc)) uc.regs[18] = context.x[*reg];
    else uc.regs[18] = apkrt_get_guest_x18();
    uc.sp = context.sp;
    uc.pc = context.pc;
    uc.pstate = context.nzcv & (0xf000'0000 | kept_pstate_bits());  // NZCV and the kept bits (ADR-0047 b2)
    auto *fpsimd = reinterpret_cast<FpsimdRecord *>(uc.reserved);
    fpsimd->head = {fpsimd_magic, sizeof(FpsimdRecord)};
    fpsimd->fpsr = static_cast<std::uint32_t>(context.fpsr);
    fpsimd->fpcr = static_cast<std::uint32_t>(context.fpcr);
    std::memcpy(fpsimd->v, context.q, sizeof fpsimd->v);
    std::size_t used = sizeof(FpsimdRecord);
    if (fault != nullptr && fault->esr != 0) {
        auto *esr = reinterpret_cast<EsrRecord *>(uc.reserved + used);
        esr->head = {esr_magic, sizeof(EsrRecord)};
        esr->esr = fault->esr;
        used += sizeof(EsrRecord);
    }
    // The end record {0, 0} is there already: the frame was cleared.
    auto *const link = reinterpret_cast<std::uint64_t *>(record);
    link[0] = context.x[29];
    link[1] = context.x[30];

    context.x[0] = static_cast<std::uint64_t>(signal);
    if (action.flags & sa_siginfo) {
        context.x[1] = frame_address;
        context.x[2] = frame_address + offsetof(LinuxSigframe, uc);
    }
    context.x[29] = record;
    context.x[30] = (action.flags & sa_restorer) ? action.restorer : default_restorer.load();
    ThreadSignals::HandlerFrame added{
        .frame = frame_address, .signal = signal, .blocks = (action.flags & sa_nodefer) == 0};
    if (switch_stack || on_alternate) {
        added.alternate_low = alternate.sp;
        added.alternate_high = alternate.sp + alternate.size;
    }
    push_handler_frame(state, uc.sp, added);
    context.sp = frame_address;
    context.pc = action.handler;

    std::uint64_t mask = state.mask.load() | action.mask;
    if ((action.flags & sa_nodefer) == 0) mask |= bit(signal);
    state.mask.store(mask & ~unblockable);
    if (switch_stack && (alternate.flags & ss_autodisarm) != 0) state.alternate_stack = {0, ss_disable, 0, 0};
    if (action.flags & sa_resethand) {
        const SpinLock lock(actions_lock);
        actions[signal] = {sig_dfl, action.flags & ~(sa_siginfo | sa_resethand), 0, 0};
    }
}

/// Delivers the thread's deliverable signals on top of `context`: each handler gets its frame,
/// the last one set up runs first, as with the kernel's loop on the way to user space. Signals
/// whose action ignores them are dropped; default actions that end the process do that.
void deliver_pending(ThreadSignals &state, GuestContext &context) {
    for (int round = 0; round < signal_count; ++round) {
        int signal;
        LinuxSiginfo info;
        std::int32_t timer;
        {
            const SpinLock lock(state.lock);
            if (!take_locked(state, ~state.mask.load(), signal, info, timer)) break;
        }
        timer_signal_taken(info, timer);
        // After the program's end nothing is delivered; its SIGKILL comes after the mark (ADR-0028).
        if (process::ended()) process::stop();
        const auto chosen = action(signal);
        if (ignored(chosen, signal)) continue;
        if (chosen.handler == sig_dfl) {
            write_held_fault_site(state);  // a crash handler's raise or abort(): the fault it took is the cause
            if (signal == 6 /* SIGABRT */) write_abort_site(context);
            // A raised signal: no fault address. A self-kill's record, noted at its kill, stands (first cause wins).
            process::note_signal(signal, info.code, 0, context.pc, context.x[30], context.x[29]);
            die_by(signal);
            return;
        }
        // A fatal signal raised (not a hardware fault, so no fault address) and taken by a guest handler: SIGABRT
        // from abort() reaches a crash reporter here, the half of a crash diagnosis the fault handler does not see.
        log_fault_to_handler(signal, info.code, 0, context.pc, false);
        setup_frame(state, signal, info, chosen, context, nullptr);
    }
    // The handler of the held fault returned and no signal ended the process on the way back: it recovered.
    if (state.held_fault.returned) state.held_fault.held = state.held_fault.returned = false;
    // Every way back into guest code comes by here: after the program's end the thread stops instead.
    if (process::ended()) process::stop();
    // A wait with a mask of its own (rt_sigsuspend, ppoll, pselect6, epoll_pwait) whose signals got
    // no handler's frame, dropped as ignored: the thread's own mask holds again, as on Linux when no
    // handler runs.
    if (state.frame_mask_set) {
        state.mask.store(state.frame_mask);
        state.frame_mask_set = false;
    }
}

/// Linux's signal, code and address for a fault the hardware raised in guest code.
struct Translated {
    int signal;
    std::int32_t code;
    Fault fault;
};

/// Whether `address` lies in any mapping of the process. Below 4 GiB lies Darwin's PAGEZERO, which a
/// Linux process does not have: nothing is mapped there for the guest.
bool mapped(std::uint64_t address) {
    if (address < (std::uint64_t{1} << 32)) return false;
    vm_address_t region = static_cast<vm_address_t>(address);
    vm_size_t size = 0;
    vm_region_basic_info_data_64_t information;
    mach_msg_type_number_t count = VM_REGION_BASIC_INFO_COUNT_64;
    mach_port_t object = MACH_PORT_NULL;
    const auto result = ::vm_region_64(mach_task_self(), &region, &size, VM_REGION_BASIC_INFO_64,
                                       reinterpret_cast<vm_region_info_t>(&information), &count, &object);
    return result == KERN_SUCCESS && region <= address;
}

/// `pc` is where the guest sees the fault: the site of an x18 island it faulted in.
Translated translate(int host_signal, const siginfo_t &host_info, const ucontext_t &uc, std::uint64_t pc) {
    const auto &exception = uc.uc_mcontext->__es;
    const std::uint64_t esr = exception.__esr;
    switch (host_signal) {
        case SIGSEGV:
        case SIGBUS: {
            constexpr std::uint64_t alignment_fault = 0x21;  // ESR DFSC
            const std::uint64_t address = exception.__far;
            if ((esr & 0x3f) == alignment_fault) return {sigbus, 1 /* BUS_ADRALN */, {address, esr}};
            // Darwin reports a fault in a mapping it has as SIGBUS; Linux: SEGV_ACCERR, else SEGV_MAPERR.
            return {sigsegv, mapped(address) ? 2 : 1, {address, esr}};
        }
        case SIGILL: return {sigill, 1 /* ILL_ILLOPC */, {pc, 0}};
        case SIGTRAP: return {sigtrap, 1 /* TRAP_BRKPT */, {pc, 0}};
        default: {  // SIGFPE, with Darwin's codes in Linux's numbers
            std::int32_t code = 0;
            switch (host_info.si_code) {
                case FPE_INTDIV: code = 1; break;
                case FPE_INTOVF: code = 2; break;
                case FPE_FLTDIV: code = 3; break;
                case FPE_FLTOVF: code = 4; break;
                case FPE_FLTUND: code = 5; break;
                case FPE_FLTRES: code = 6; break;
                case FPE_FLTINV: code = 7; break;
                case FPE_FLTSUB: code = 8; break;
                default: break;
            }
            return {sigfpe, code, {reinterpret_cast<std::uint64_t>(host_info.si_addr), 0}};
        }
    }
}

void handle_fault(int host_signal, siginfo_t *host_info, void *raw) {
    auto &uc = *static_cast<ucontext_t *>(raw);
    threads::GuestThread *thread = threads::current();
    if (thread == nullptr || thread->signals.in_runtime.load()) {
        // Not guest code: the fault is the runtime's own. The handler from before the runtime's
        // (the default one, or a sanitizer's) takes over when the instruction faults again.
        for (std::size_t index = 0; index < std::size(fault_signals); ++index) {
            if (fault_signals[index] == host_signal) ::sigaction(host_signal, &previous_fault_actions[index], nullptr);
        }
        return;
    }
    // A fault of a thread that has yet to stop after the program's end: it stops now (ADR-0028).
    if (process::ended()) process::stop();
    if (host_signal == SIGTRAP) {
        if (const auto trap = islands::jump_table_trap(uc.uc_mcontext->__ss.__pc, apkrt_get_guest_x18())) {
            // The guest's handler would return to the same brk forever (ADR-0020 X2d): stop here.
            char message[islands::message_capacity];
            static_cast<void>(::write(STDERR_FILENO, message, islands::describe(*trap, message, sizeof message)));
            die_by(sigtrap);
            return;
        }
    }
    auto &state = thread->signals;
    auto context = context_from(uc);
    // Inside an x18 island, the guest faults at the site (ADR-0020 X4).
    if (std::uint64_t x18 = apkrt_get_guest_x18(); islands::leave(context, x18)) apkrt_set_guest_x18(x18);
    const auto translated = translate(host_signal, *host_info, uc, context.pc);
    const auto chosen = action(translated.signal);
    // A fault that is blocked, ignored or left to the default ends the process, as on Linux. Before it ends: the
    // fault-site line of a real session, and the record of the cause (ADR-0032 decision 8).
    if (chosen.handler == sig_dfl || chosen.handler == sig_ign || (state.mask.load() & bit(translated.signal)) != 0) {
        // A fault inside a crash handler: the line names the fault the handler was handed, the crash's cause.
        if (!write_held_fault_site(state)) {
            bool renamed = false;
            const std::uint64_t guest_x18 = guest_x18_at(context, renamed);
            write_fault_site(translated.signal, translated.fault.address, context, guest_x18, renamed,
                             history_now());
        }
        process::note_signal(translated.signal, translated.code, translated.fault.address, context.pc, context.x[30],
                             context.x[29]);
        die_by(translated.signal);
        return;
    }
    LinuxSiginfo info{};
    info.signo = translated.signal;
    info.code = translated.code;
    info.fields.address = translated.fault.address;
    log_fault_to_handler(translated.signal, translated.code, translated.fault.address, context.pc, true);
    hand_fault(state, translated.signal, translated.code, translated.fault.address, context.pc);
    const LinuxStack alternate = state.alternate_stack;  // as setup_frame finds it (SS_AUTODISARM may change it)
    // A real session holds the first SIGSEGV or SIGBUS it hands over until its handler returns (write_held_fault_site).
    auto &held = state.held_fault;
    const bool hold = fault_site_enabled && !held.held && (translated.signal == sigsegv || translated.signal == sigbus);
    if (hold) {
        held.context = context;
        held.guest_x18 = guest_x18_at(context, held.guest_x18_renamed);
        held.history_upto = history_now();
    }
    setup_frame(state, translated.signal, info, chosen, context, &translated.fault);
    handed_frame(state, context.sp, alternate);  // setup_frame leaves sp at the frame
    if (hold) {
        held.signal = translated.signal;
        held.address = translated.fault.address;
        held.frame = context.sp;  // setup_frame leaves sp at the frame
        held.returned = false;
        held.held = true;
    }
    apply(context, uc);
}

/// For a thread stopped `host_returning`: the guest's state after the host call, as if the exit had
/// run to its end, without the SA_RESTART rule: a host call is never made again (ADR-0030, A1).
GuestContext after_host_call(const ucontext_t &uc) {
    auto context = context_from(uc);
    context.pc = context.x[30];  // the return address the exit popped
    return context;
}

/// The runtime signal: resume a context the thread asked for, or deliver guest signals that
/// another thread sent while this one ran guest code. Runtime code finishes first: in the syscall
/// entry the exit delivers them, and in the exit the thread counts as returned (ADR-0025).
void handle_runtime_signal(int, siginfo_t *, void *raw) {
    auto &uc = *static_cast<ucontext_t *>(raw);
    const auto *request = static_cast<const GuestContext *>(::pthread_getspecific(request_key));
    threads::GuestThread *thread = threads::current();
    // Every runtime signal sent before this one arrived has arrived with it: they do not queue, and one
    // sent while this handler runs arrives when it returns (ADR-0030, A3).
    if (thread != nullptr) thread->signals.nudges_seen.store(thread->signals.nudged.load());
    GuestContext context;
    if (request != nullptr) {
        context = *request;
        ::pthread_setspecific(request_key, nullptr);
    } else {
        if (thread == nullptr) return;
        auto &state = thread->signals;
        const auto stopped = where_stopped(uc.uc_mcontext->__ss.__pc, state.in_runtime.load());
        if (stopped == Stopped::in_runtime) return;
        if ((state.pending.load() & ~state.mask.load()) == 0) return;
        if (stopped == Stopped::returning) {
            context = after_syscall_exit(uc, state.pending.load() & ~state.mask.load());
        } else if (stopped == Stopped::leaving_loader) {
            context = after_loader_call(uc);
        } else if (stopped == Stopped::host_returning) {
            context = after_host_call(uc);
        } else {
            context = context_from(uc);
        }
    }
    if (thread != nullptr) {
        auto &state = thread->signals;
        deliver_pending(state, context);
        // Back to guest code, the context asked for or a handler, when this handler returns. A sender
        // that still found the thread in host code sent no runtime signal; a look after the store finds
        // what it added (ADR-0030, A3).
        state.in_runtime.store(guest_code);
        if ((state.pending.load() & ~state.mask.load()) != 0) deliver_pending(state, context);
    }
    apply(context, uc);
}

/// Sends the runtime signal to another guest thread, unless it runs host code (ADR-0030, decision 1):
/// counted while this thread looks and sends, so that the thread's way into host code can wait for it
/// (A3, enter_host_code).
void nudge(ThreadSignals &state) {
    state.nudging.fetch_add(1);
    if (state.in_runtime.load() != host_code) {
        ::pthread_kill(state.host, runtime_signal);
        state.nudged.fetch_add(1);
    }
    state.nudging.fetch_sub(1);
}

void install_handlers() {
    // On by default in a Debug build (no NDEBUG) -- deploy.sh's iPhone build is one, so it logs a guest's fault with no
    // shell to set an env var -- and off in a Release build (NDEBUG). MINATO_FAULT_LOG=0/1 overrides either way. Read
    // once here, in normal context, so the handler path only reads the flag.
    if (const char *env = ::getenv("MINATO_FAULT_LOG")) {
        fault_log_enabled = std::strcmp(env, "0") != 0;
    } else {
#ifdef NDEBUG
        fault_log_enabled = false;
#else
        fault_log_enabled = true;
#endif
    }
    fault_log_page_size = static_cast<std::uint64_t>(::getpagesize());
    fault_site_enabled = ::getenv("MINATO_LOADER_LOG") != nullptr;  // a real session's flag (see write_fault_site)
    crash::enable_history(fault_site_enabled);  // the thread's last syscalls for the fault-history line
    ::pthread_key_create(&request_key, nullptr);
    struct sigaction action {};
    action.sa_sigaction = handle_runtime_signal;
    action.sa_flags = SA_SIGINFO | SA_ONSTACK;
    sigfillset(&action.sa_mask);
    ::sigaction(runtime_signal, &action, nullptr);
    action.sa_sigaction = handle_fault;
    for (std::size_t index = 0; index < std::size(fault_signals); ++index) {
        ::sigaction(fault_signals[index], &action, &previous_fault_actions[index]);
    }
    // A write to a closed pipe: the syscall layer answers EPIPE and raises the guest's SIGPIPE.
    struct sigaction ignore {};
    ignore.sa_handler = SIG_IGN;
    ::sigaction(SIGPIPE, &ignore, nullptr);
}

/// Linux restarts these after a handler only when they return EINTR on their own, never through
/// SA_RESTART: sleeps, waits with a timeout, sigsuspend, sigtimedwait (kernel/signal.c, the
/// ERESTARTNOHAND and ERESTART_RESTARTBLOCK cases); and a socket's calls while it has a timeout for
/// their direction (sock_intr_errno, sockets.h).
bool restartable(std::uint64_t number, const apkrt_syscall_frame &frame) {
    switch (number) {
        case 22:   // epoll_pwait
        case 72:   // pselect6
        case 73:   // ppoll
        case 101:  // nanosleep
        case 115:  // clock_nanosleep
        case 133:  // rt_sigsuspend
        case 137:  // rt_sigtimedwait
        case 441:  // epoll_pwait2
            return false;
        case 98:  // futex: FUTEX_WAIT with a timeout comes back through restart_syscall, as EINTR here
            return frame.x[3] == 0;
        default:
            return sockets::restarts(number, static_cast<int>(frame.x[31]));
    }
}

/// The guest's state after the syscall of `frame` (sp just above the frame), with the SA_RESTART rule
/// for the `deliverable` signals.
GuestContext after_syscall(const apkrt_syscall_frame &frame, std::uint64_t sp, std::uint64_t deliverable) {
    auto context = context_after_syscall(frame, sp);
    constexpr std::uint64_t eintr = static_cast<std::uint64_t>(-4);
    if (frame.x[0] == eintr && restartable(frame.x[8], frame) && (action(next_signal(deliverable)).flags & sa_restart)) {
        // As the kernel's -ERESTARTSYS: back to the svc, with its first argument, after the handler.
        // Without a veneer, the word before the return address is the call of the entry itself.
        context.x[0] = frame.x[31];
        context.pc -= 4;
    }
    return context;
}

}  // namespace

bool in_handler(const ThreadSignals &state, std::uint64_t sp) {
    const std::uint64_t mask = state.mask.load();
    for (int index = 0; index < state.handler_frame_count; ++index) {
        const auto &each = state.handler_frames[index];
        if (sp > each.frame) continue;  // at its entry sp is the frame
        if (each.alternate_high != 0) {
            if (sp >= each.alternate_low) return true;
            continue;
        }
        if (each.blocks && (mask & bit(each.signal)) == 0) continue;  // left by siglongjmp
        std::uint64_t low = 0, high = 0;
        mapping_bounds(each.frame, low, high);
        if (sp >= low && sp < high) return true;
    }
    return false;
}

ThreadSignals &current() {
    threads::GuestThread *thread = threads::current();
    return thread != nullptr ? thread->signals : host_thread_signals;
}

void check_handed_fault(std::uint64_t stack, std::uint64_t number, std::uint64_t first) {
    if (handed_waiting.load(std::memory_order_relaxed) == 0) return;
    auto &handed = current().handed;
    if (!handed.active) return;
    // The handler and what it calls run below its frame, down to its alternate stack's base when it has one; a call
    // from anywhere else comes after the handler left without rt_sigreturn.
    if (stack >= handed.frame || stack < handed.stack_low) {
        write_handed(handed, crash::FaultBackHow::left, 0);
        settle_handed(handed);
        return;
    }
    ++handed.syscalls;
    constexpr std::uint64_t exit = 93, exit_group = 94;  // Linux arm64's
    if (number == exit || number == exit_group) {
        write_handed(handed, number == exit ? crash::FaultBackHow::exit_thread : crash::FaultBackHow::exit,
                     static_cast<std::int32_t>(first));
        settle_handed(handed);
    }
}

void install() {
    std::call_once(installed, install_handlers);
}

void set_default_restorer(std::uint64_t address) {
    default_restorer.store(address);
}

void resume(const GuestContext &context) {
    install();
    sigset_t runtime;
    sigemptyset(&runtime);
    sigaddset(&runtime, runtime_signal);
    ::pthread_sigmask(SIG_UNBLOCK, &runtime, nullptr);
    ::pthread_setspecific(request_key, &context);
    ::pthread_kill(::pthread_self(), runtime_signal);
    // The handler did not run: XNU drops a signal that a thread sends itself once another thread's exit is under
    // way, and holds the thread a moment later. After the program's end the thread stops, as the handler would
    // have stopped it; before it, the thread sends the signal again until it arrives or the exit holds it. Only a
    // signal that does not arrive within a second is the runtime's failure.
    for (int attempt = 0; attempt < 1000; ++attempt) {
        if (process::ended()) process::stop();
        ::usleep(1000);
        ::pthread_kill(::pthread_self(), runtime_signal);
    }
    static const char message[] = "apkrt: a thread could not resume guest code\n";
    static_cast<void>(::write(STDERR_FILENO, message, sizeof message - 1));
    process::exit(127);
}

void enter_guest(std::uint64_t entry, std::uint64_t stack_pointer) {
    GuestContext context{};  // every register 0, the flags, FPSR and FPCR as well
    context.pc = entry;
    context.sp = stack_pointer;
    context.nzcv = live_pstate_bits();  // SSBS and DIT as the thread has them
    resume(context);
}

LinuxSigaction action(int signal) {
    const SpinLock lock(actions_lock);
    return actions[signal];
}

void set_action(int signal, const LinuxSigaction &value) {
    {
        const SpinLock lock(actions_lock);
        actions[signal] = value;
    }
    // POSIX: a signal set to be ignored is dropped where it is pending, a POSIX timer's entry too
    // (flush_sigqueue_mask).
    if (!ignored(value, signal)) return;
    std::vector<std::int32_t> timers;
    const auto drop = [&](ThreadSignals &state) {
        const SpinLock lock(state.lock);
        drop_locked(state, signal, timers);
    };
    threads::for_each([&](threads::GuestThread &thread) { drop(thread.signals); });
    drop(process_signals);
    for (const std::int32_t timer : timers) timer_signal_dropped(timer, true);
}

ThreadSignals::~ThreadSignals() {
    if (const int descriptor = wait_queue.load(); descriptor >= 0) ::close(descriptor);
    // A thread that ends takes its pending signals with it (flush_sigqueue). A POSIX timer whose entry was among them
    // goes on: a process-directed one's would wait in Linux's shared set, a thread's finds its thread gone next time.
    for (int index = 0; index < queued; ++index) {
        if (queue[index].timer >= 0) timer_signal_dropped(queue[index].timer, false);
    }
}

void raise_signal_word(ThreadSignals &state) {
    state.wake.fetch_add(1);
    ::os_sync_wake_by_address_all(&state.wake, sizeof(std::uint32_t), OS_SYNC_WAKE_BY_ADDRESS_NONE);
}

void notify(ThreadSignals &state) {
    raise_signal_word(state);
    // A thread whose kqueue is not there yet makes it before it checks for signals (wait_queue_of).
    if (const int descriptor = state.wait_queue.load(); descriptor >= 0) {
        struct kevent trigger;
        EV_SET(&trigger, 0, EVFILT_USER, 0, NOTE_TRIGGER, 0, nullptr);
        ::kevent(descriptor, &trigger, 1, nullptr, 0, nullptr);
    }
}

int wait_queue_of(ThreadSignals &state) {
    if (const int present = state.wait_queue.load(); present >= 0) return present;
    const int made = ::kqueue();
    if (made < 0) return -1;
    // The user event stays triggered until a kevent takes it (EV_CLEAR), whenever notify() came.
    struct kevent user;
    EV_SET(&user, 0, EVFILT_USER, EV_ADD | EV_CLEAR, 0, 0, nullptr);
    if (::kevent(made, &user, 1, nullptr, 0, nullptr) != 0) {
        ::close(made);
        return -1;
    }
    ::fcntl(made, F_SETFD, FD_CLOEXEC);
    state.wait_queue.store(made);
    return made;
}

namespace {

/// send_to_thread, with the POSIX timer `timer` whose signal it is, or -1: a timer's dropped signal answers 1.
long send_to_thread_as(std::int32_t tid, int signal, const LinuxSiginfo &info, std::int32_t timer) {
    long result = -3;  // ESRCH
    threads::find(tid, [&](threads::GuestThread &thread) {
        result = 0;
        if (signal == 0) return;
        // Linux drops a signal that would be ignored right away, unless it is blocked.
        if (ignored(action(signal), signal) && (thread.signals.mask.load() & bit(signal)) == 0) {
            if (timer >= 0) result = 1;
            return;
        }
        result = enqueue(thread.signals, signal, info, timer);
        if (result != 0) return;
        notify(thread.signals);
        // The calling thread takes it at the end of this syscall; another one gets the runtime
        // signal, which also interrupts a blocking call it might be in, unless it runs host code:
        // then the host call's exit finds the signal.
        if (&thread != threads::current() && thread.signals.host != pthread_t{}) nudge(thread.signals);
    });
    return result;
}

}  // namespace

void stop_other_threads() {
    const threads::GuestThread *self = threads::current();
    LinuxSiginfo info{};
    info.signo = sigkill;
    threads::for_each([&](threads::GuestThread &thread) {
        if (&thread == self) return;
        enqueue(thread.signals, sigkill, info);
        notify(thread.signals);
        // A thread that has yet to start finds the end on its way into guest code.
        if (thread.signals.host != pthread_t{}) nudge(thread.signals);
    });
}

namespace {

/// send_to_process, with the POSIX timer `timer` whose signal it is, or -1: a timer's dropped signal answers 1.
long send_to_process_as(int signal, const LinuxSiginfo &info, std::int32_t timer) {
    // The calling thread unless it blocks the signal, else the first thread that does not. A host thread (the
    // timers') has no mask of the guest's: the first thread that does not block it.
    threads::GuestThread *self = threads::current();
    const std::int32_t none = self != nullptr ? self->tid : 0;
    std::int32_t target = none;
    if (signal != 0 && (self == nullptr || (self->signals.mask.load() & bit(signal)) != 0)) {
        long kept = 1;
        {
            const SpinLock lock(process_signals.lock);
            threads::for_each([&](threads::GuestThread &thread) {
                if (target == none && (thread.signals.mask.load() & bit(signal)) == 0) target = thread.tid;
            });
            // Every thread blocks it: it waits with the process, as with ART, whose signal catcher takes the
            // SIGQUIT every thread blocks in sigwait.
            if (target == none) kept = enqueue_locked(process_signals, signal, info, timer);
        }
        if (kept != 1) {
            if (kept == 0) threads::for_each([](threads::GuestThread &thread) { notify(thread.signals); });
            return kept;
        }
    }
    return send_to_thread_as(target != 0 ? target : ::getpid(), signal, info, timer);
}

}  // namespace

long send_to_thread(std::int32_t tid, int signal, const LinuxSiginfo &info) {
    return send_to_thread_as(tid, signal, info, -1);
}

long send_to_process(int signal, const LinuxSiginfo &info) {
    return send_to_process_as(signal, info, -1);
}

long send_timer_signal(std::int32_t tid, int signal, const LinuxSiginfo &info, std::int32_t timer) {
    return tid != 0 ? send_to_thread_as(tid, signal, info, timer) : send_to_process_as(signal, info, timer);
}

void claim_process_signals(ThreadSignals &state) {
    if (process_signals.pending.load() == 0) return;
    std::vector<std::int32_t> lost;
    {
        const SpinLock lock(process_signals.lock);
        int signal;
        LinuxSiginfo info;
        std::int32_t timer;
        while (take_locked(process_signals, ~state.mask.load(), signal, info, timer)) {
            if (enqueue(state, signal, info, timer, true) != 0 && timer >= 0) lost.push_back(timer);
        }
    }
    for (const std::int32_t timer : lost) timer_signal_dropped(timer, false);
}

bool take(ThreadSignals &state, std::uint64_t allowed, int &signal, LinuxSiginfo &info) {
    bool taken;
    std::int32_t timer;
    {
        const SpinLock lock(state.lock);
        taken = take_locked(state, allowed, signal, info, timer);
    }
    if (!taken) {
        const SpinLock lock(process_signals.lock);  // the thread's own first, as Linux's dequeue_signal
        taken = take_locked(process_signals, allowed, signal, info, timer);
    }
    if (taken) timer_signal_taken(info, timer);
    return taken;
}

std::uint64_t pending(const ThreadSignals &state) {
    return state.pending.load() | process_signals.pending.load();
}

namespace {

bool within(std::uint64_t pc, const void *begin, const void *end) {
    return pc >= reinterpret_cast<std::uint64_t>(begin) && pc < reinterpret_cast<std::uint64_t>(end);
}

}  // namespace

Stopped where_stopped(std::uint64_t pc, bool in_runtime) {
    if (within(pc, apkrt_syscall_returning, apkrt_syscall_returned)) return Stopped::returning;
    if (within(pc, apkrt_loader_back, apkrt_loader_end)) return Stopped::leaving_loader;
    if (within(pc, apkrt_host_call_returning, apkrt_host_call_returned)) return Stopped::host_returning;
    // The entries before their stores, a loader stub on its way into the loader, and apkrt_call_guest's
    // words after the guest code returned, before it sets the flag again.
    if (in_runtime || within(pc, reinterpret_cast<const void *>(&apkrt_syscall_entry), apkrt_syscall_entered) ||
        within(pc, reinterpret_cast<const void *>(&apkrt_host_call), apkrt_host_call_entered) ||
        within(pc, apkrt_loader_stubs, apkrt_loader_back) ||
        within(pc, reinterpret_cast<const void *>(&apkrt_call_guest), apkrt_call_guest_end)) {
        return Stopped::in_runtime;
    }
    return Stopped::in_guest_code;
}

void enter_host_code(ThreadSignals &state) {
    state.in_runtime.store(host_code);
    // Another thread that looked at in_runtime before this store sends its runtime signal: wait for it.
    // One that looks after it finds host code and sends none.
    while (state.nudging.load() != 0) std::this_thread::yield();
    const auto sent = state.nudged.load();
    if (sent == state.nudges_seen.load()) return;  // the handler ran after the last of them
    // The last may still be pending: unblocking the runtime signal delivers what is pending on the
    // thread before pthread_sigmask returns (XNU sets the thread's AST).
    sigset_t runtime;
    sigemptyset(&runtime);
    sigaddset(&runtime, runtime_signal);
    ::pthread_sigmask(SIG_UNBLOCK, &runtime, nullptr);
    state.nudges_seen.store(sent);
}

void leave_host_code(ThreadSignals &state, std::uint8_t side) {
    state.in_runtime.store(side);
    // A sender that still found host code sent no runtime signal: the thread's next look at its pending
    // signals must find what it added (ADR-0030, A3).
    std::atomic_thread_fence(std::memory_order_seq_cst);
}

GuestContext after_syscall_exit(const ucontext_t &uc, std::uint64_t deliverable) {
    const auto &machine = *uc.uc_mcontext;
    if (machine.__ss.__pc != reinterpret_cast<std::uint64_t>(apkrt_syscall_return)) {
        const auto &frame = *reinterpret_cast<const apkrt_syscall_frame *>(machine.__ss.__sp);
        return after_syscall(frame, machine.__ss.__sp + sizeof frame, deliverable);
    }
    // At the ret the frame lies below sp: the registers hold it, the first argument in x16.
    apkrt_syscall_frame frame{};
    for (int index = 0; index < 29; ++index) frame.x[index] = machine.__ss.__x[index];
    frame.x[29] = machine.__ss.__fp;
    frame.x[30] = machine.__ss.__lr;
    frame.x[31] = machine.__ss.__x[16];
    frame.nzcv = machine.__ss.__cpsr & 0xf000'0000u;
    frame.fpsr = machine.__ns.__fpsr;
    std::memcpy(frame.q, machine.__ns.__v, sizeof frame.q);
    return after_syscall(frame, machine.__ss.__sp, deliverable);
}

GuestContext after_loader_call(const ucontext_t &uc) {
    auto context = context_from(uc);
    if (context.pc == reinterpret_cast<std::uint64_t>(apkrt_loader_back)) {  // before the ldp x16, x30, [sp], #16
        const auto *saved = reinterpret_cast<const std::uint64_t *>(context.sp);
        context.x[16] = saved[0];
        context.x[30] = saved[1];
        context.sp += 16;
    }
    context.pc = context.x[30];
    return context;
}

ThreadSignals *at_syscall_exit() {
    threads::GuestThread *thread = threads::current();
    return thread != nullptr ? &thread->signals : nullptr;
}

void deliver_at_syscall_exit(const apkrt_syscall_frame &frame) {
    auto &state = current();
    resume(after_syscall(frame, reinterpret_cast<std::uint64_t>(&frame + 1), state.pending.load() & ~state.mask.load()));
}

bool read_frame(std::uint64_t address, GuestContext &context) {
    if (address % 16 != 0 || address == 0) return false;
    const auto &frame = *reinterpret_cast<const LinuxSigframe *>(address);
    const auto &uc = frame.uc;
    const FpsimdRecord *fpsimd = nullptr;
    for (std::size_t offset = 0; offset + sizeof(RecordHeader) <= sizeof uc.reserved;) {
        const auto *head = reinterpret_cast<const RecordHeader *>(uc.reserved + offset);
        if (head->magic == 0) break;
        if (head->size < sizeof(RecordHeader) || head->size > sizeof uc.reserved - offset) return false;
        if (head->magic == fpsimd_magic && head->size == sizeof(FpsimdRecord)) {
            fpsimd = reinterpret_cast<const FpsimdRecord *>(head);
        }
        offset += head->size;
    }
    if (fpsimd == nullptr) return false;
    std::memcpy(context.x, uc.regs, sizeof context.x);
    apkrt_set_guest_x18(uc.regs[18]);
    // When the handler returns into a (c)-renamed range, its (possibly changed) x18 must reach the rename register
    // the function resumes on, not only slot 11 (ADR-0020 must-have 6); the next exit sync reconciles slot 11.
    if (const auto reg = islands::c_range_register(uc.pc)) context.x[*reg] = uc.regs[18];
    context.sp = uc.sp;
    context.pc = uc.pc;
    // NZCV, and the kept bits as the frame has them, as Linux's restore_sigframe takes PSTATE (ADR-0047 b2).
    context.nzcv = uc.pstate & (0xf000'0000 | kept_pstate_bits());
    context.fpsr = fpsimd->fpsr;
    context.fpcr = fpsimd->fpcr;
    std::memcpy(context.q, fpsimd->v, sizeof context.q);
    auto &state = current();
    state.mask.store(uc.sigmask & ~unblockable);
    claim_process_signals(state);
    auto stack = uc.stack;
    stack.flags &= ss_disable | ss_autodisarm;
    state.alternate_stack = stack;
    // The held fault's handler returns (write_held_fault_site): deliver_pending drops the hold unless a signal ends
    // the process on the way back, as one the handler raised does.
    if (state.held_fault.held && state.held_fault.frame == address) state.held_fault.returned = true;
    if (state.handed.active && state.handed.frame == address) handed_returned(state, uc.pc);
    pop_handler_frame(state, address);
    // Last, once the whole frame is restored: a handler that returns into a relocated exclusive window
    // body must re-enter the island, not the original body, which iOS runs with x18 cleared to 0 (X4h).
    islands::reenter(context, apkrt_get_guest_x18());
    return true;
}

}  // namespace apkrt::signals

// The entry's context has NZCV at most: the kept PSTATE bits stay as the thread has them.
extern "C" void apkrt_call_guest_enter(const apkrt::GuestContext *context) {
    auto entry = *context;
    entry.nzcv |= apkrt::live_pstate_bits();
    apkrt::signals::resume(entry);
}

extern "C" void apkrt_host_call_deliver(const apkrt::GuestContext *context) {
    auto back = *context;
    back.nzcv |= apkrt::live_pstate_bits();
    apkrt::signals::resume(back);
}

extern "C" void apkrt_settle_runtime_signals(apkrt::signals::ThreadSignals *state) {
    apkrt::signals::enter_host_code(*state);
}
