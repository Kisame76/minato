// Guest signals (M2 step 5c, ARCHITECTURE.md 4.5, R9). The runtime keeps the Linux signal state of
// every guest thread itself: dispositions, masks, pending and queued signals, alternate stacks.
// Host signals serve three purposes only:
//   - SIGURG, the runtime signal: a thread sends it to itself to resume guest code in any register
//     state (clone, rt_sigreturn, delivery at syscall exit), and to other threads to make them look
//     at their pending guest signals (tgkill), interrupting a blocking host call on the way;
//   - hardware faults in guest code (SIGSEGV, SIGBUS, SIGILL, SIGTRAP, SIGFPE), translated into the
//     Linux signal, code and address;
//   - dying by a signal whose default action ends the process.
// A guest handler runs the way the Linux kernel runs it: with an rt_sigframe (siginfo, ucontext with
// all registers, FPSIMD and ESR records) on the guest's stack or alternate stack, and returns
// through its restorer and rt_sigreturn, which restores whatever the handler left in the ucontext.
#pragma once

#include "guest_context.h"
#include "syscall_frame.h"

#include <pthread.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <optional>

namespace apkrt::signals {

constexpr int signal_count = 64;

constexpr std::uint64_t bit(int signal) {
    return std::uint64_t{1} << (signal - 1);
}

/// siginfo_t as Linux fills it on arm64 (include/uapi/asm-generic/siginfo.h).
struct LinuxSiginfo {
    std::int32_t signo;
    std::int32_t error;
    std::int32_t code;
    std::int32_t padding;
    union {
        struct {
            std::int32_t pid;  // kill, tgkill, sigqueue
            std::uint32_t uid;
            std::uint64_t value;  // sigqueue's si_value
        } sender;
        std::uint64_t address;  // faults
        std::uint8_t raw[112];
    } fields;
};
static_assert(sizeof(LinuxSiginfo) == 128);

/// struct sigaction as the Linux kernel takes it on arm64 (include/linux/signal_types.h).
struct LinuxSigaction {
    std::uint64_t handler;
    std::uint64_t flags;
    std::uint64_t restorer;
    std::uint64_t mask;
};

/// stack_t as Linux lays it out on arm64: size after flags, Darwin has it the other way round.
struct LinuxStack {
    std::uint64_t sp;
    std::int32_t flags;
    std::int32_t padding;
    std::uint64_t size;
};

// si_code values (include/uapi/asm-generic/siginfo.h).
constexpr std::int32_t si_user = 0;
constexpr std::int32_t si_queue = -1;
constexpr std::int32_t si_tkill = -6;
// stack_t flags.
constexpr std::int32_t ss_onstack = 1;
constexpr std::int32_t ss_disable = 2;
constexpr std::int32_t ss_autodisarm = std::int32_t(1u << 31);

/// The values of ThreadSignals::in_runtime (ADR-0030, A2).
enum Side : std::uint8_t {
    guest_code = 0,
    runtime_code = 1,
    host_code = 2,  // inside a call from guest code into host code (ADR-0030, decision 1)
};

/// The signal state of one guest thread. Its own host signal handler reads and changes it; other
/// threads only add signals, under `lock`.
struct ThreadSignals {
    std::atomic<std::uint64_t> mask{0};
    std::atomic<std::uint64_t> pending{0};  // signals waiting, standard and real-time
    // Which code the thread runs (Side): in runtime or host code, signals wait until it goes back to
    // guest code, and a fault is the runtime's. It changes exactly where the code changes sides
    // (ADR-0025): the syscall entry sets it, the syscall exit and the resume of a context clear it;
    // the host call entry sets host_code and its exit clears it (ADR-0030). A new thread starts in
    // the runtime.
    std::atomic<std::uint8_t> in_runtime{runtime_code};
    // ADR-0030, A3: no runtime signal reaches host code. Other threads count themselves in `nudging`
    // from before they look at in_runtime until their runtime signal is sent, and count what they
    // sent in `nudged`; the runtime signal's handler notes in `nudges_seen` what it found in `nudged`.
    std::atomic<std::uint32_t> nudging{0};
    std::atomic<std::uint32_t> nudged{0};
    std::atomic<std::uint32_t> nudges_seen{0};
    // ADR-0030, decision 1: the host calls the thread is inside, the innermost last, each with where
    // it returns to and the stack pointer it was made with.
    std::uint32_t host_calls = 0;
    struct HostCall {
        std::uint64_t return_address;
        std::uint64_t stack_pointer;
    };
    static constexpr std::uint32_t host_call_capacity = 16;
    HostCall host_call_stack[host_call_capacity] = {};
    LinuxSiginfo info[signal_count + 1] = {};  // what came with each pending standard signal
    std::uint64_t with_info = 0;                 // the standard signals info[] holds one of
    struct Queued {
        int signal;
        LinuxSiginfo info;
        std::int32_t timer = -1;  // a POSIX timer's own entry, as Linux's preallocated sigqueue: its id
    };
    // Real-time signals queue, in order, and each POSIX timer's signal has an entry of its own, standard ones too.
    static constexpr int queue_capacity = 64;
    Queued queue[queue_capacity] = {};
    int queued = 0;
    std::atomic_flag lock = ATOMIC_FLAG_INIT;
    LinuxStack alternate_stack{0, ss_disable, 0, 0};
    // Raised whenever a signal is sent to the thread or a futex wake takes it: every blocking syscall
    // of the thread that does not wait on descriptors sleeps on it (ADR-0026, syscalls.h wait_until).
    std::atomic<std::uint32_t> wake{0};
    // The thread's kqueue for its waits on descriptors (ADR-0027, decision 6; syscalls.h
    // wait_for_descriptors), made at its first such wait, with a user event that notify() triggers
    // along with the signal word; -1 before. Closed with the state, once the thread has ended.
    std::atomic<int> wait_queue{-1};
    // sigsuspend: the mask the handler's frame returns to, instead of the temporary one.
    bool frame_mask_set = false;
    std::uint64_t frame_mask = 0;
    std::atomic<pthread_t> host{};  // set once the thread runs; other threads read it to signal it
    // A real session's SIGSEGV or SIGBUS that the thread handed to a guest handler (an app's crash reporter), held until
    // the handler has returned: when the thread dies before, by a signal the handler raised, abort() or a fault of the
    // handler's own, the fault-site line names this fault, not the death (signals.cpp, write_held_fault_site). Only
    // the thread's own signal handlers read and write it.
    struct HeldFault {
        bool held = false;
        bool returned = false;      // rt_sigreturn read the handler's frame back: dropped once the signals are delivered
        int signal = 0;
        std::uint64_t address = 0;  // the fault address
        std::uint64_t frame = 0;    // the handler's frame, the one rt_sigreturn reads back when the handler returns
        GuestContext context{};     // the guest's state at the fault
        std::uint64_t guest_x18 = 0;     // the guest's x18 then, as setup_frame resolves it
        bool guest_x18_renamed = false;  // from a (c) range's rename register, not TSD slot 11
        std::uint64_t history_upto = 0;  // the thread's syscall history count then (the fault-history line)
    } held_fault;
    // A real session's fault that the thread handed to a guest handler, until its way back shows: the fault-back line
    // (signals.cpp, crash_report.h write_fault_back_line). Only the thread itself reads and writes it, in its signal
    // handlers and its syscalls.
    struct HandedFault {
        bool active = false;          // the handler runs: the fault has not come back yet
        bool returned_same = false;   // it came back by rt_sigreturn to the faulting pc: the same fault again refaults
        int signal = 0;
        std::int32_t code = 0;
        std::uint32_t number = 0;     // among the faults handed to a handler in the process, from 1
        std::uint32_t refaults = 0;
        std::uint32_t syscalls = 0;   // the handler's, since the latest hand-over
        std::uint64_t pc = 0;         // the guest's pc at the fault
        std::uint64_t frame = 0;      // the handler's frame, which rt_sigreturn reads back
        std::uint64_t stack_low = 0;  // the handler runs in [stack_low, frame): its alternate stack's base, or 0
        std::uint64_t returned_at = 0;  // the thread's syscall history count at the latest return
    } handed;
    // The frames of the guest signal handlers the thread runs, oldest first (setup_frame): a handler runs at or below
    // its frame, on the alternate stack [alternate_low, alternate_high) the frame lies on, or on the thread's own
    // stack (both 0). One that returns goes at rt_sigreturn, with every one set up after it. One that a handler left
    // by siglongjmp goes when a frame set up later on the same stack (the same alternate stack, or the own stack)
    // lies at or above it, or interrupts an sp above it; frames on another stack stay. Setting a frame up reads no
    // mapping: delivery stays cheap for runtimes that stop threads by signals. For in_handler. Only the thread itself
    // reads and writes it.
    struct HandlerFrame {
        std::uint64_t frame = 0;
        std::uint64_t alternate_low = 0;
        std::uint64_t alternate_high = 0;
        int signal = 0;
        bool blocks = false;  // its signal stays blocked while it runs (no SA_NODEFER)
    };
    static constexpr int handler_frame_capacity = 8;
    HandlerFrame handler_frames[handler_frame_capacity];
    int handler_frame_count = 0;

    ThreadSignals() = default;
    ~ThreadSignals();
    ThreadSignals(const ThreadSignals &) = delete;
    ThreadSignals &operator=(const ThreadSignals &) = delete;
};
static_assert(offsetof(ThreadSignals, mask) == 0 && offsetof(ThreadSignals, pending) == 8 &&
                  offsetof(ThreadSignals, in_runtime) == 16 && sizeof(std::atomic<std::uint8_t>) == 1 &&
                  offsetof(ThreadSignals, nudging) == 20 && offsetof(ThreadSignals, nudged) == 24 &&
                  offsetof(ThreadSignals, nudges_seen) == 28 && offsetof(ThreadSignals, host_calls) == 32 &&
                  offsetof(ThreadSignals, host_call_stack) == 40 && sizeof(ThreadSignals::HostCall) == 16,
              "layout used by syscall_entry.S");

/// The signal state of the calling thread: its guest thread's, or a state of its own for a host
/// thread that makes guest syscalls (tests).
ThreadSignals &current();

/// Installs the runtime's host signal handlers, once for the process; before guest code runs.
void install();

/// The address signal handlers without SA_RESTORER return to (libc.so's __apkrt_sigreturn).
void set_default_restorer(std::uint64_t address);

/// Continues the calling guest thread in `context`, and first delivers the guest signals it can
/// take, as the Linux kernel does on its way back to user space. The thread stays in the runtime
/// until the runtime signal's handler switches to the context; after the program's end it stops
/// instead (process::stop), also when an exit under way drops the signal. Never returns.
[[noreturn]] void resume(const GuestContext &context);

/// Starts guest code at `entry` the way Linux starts an executable: the stack pointer at
/// `stack_pointer`, every other register zero, and the thread in guest code from the first word, with
/// what became pending while the runtime worked delivered first (ADR-0025). Never returns.
[[noreturn]] void enter_guest(std::uint64_t entry, std::uint64_t stack_pointer);

/// The disposition of a signal, and setting it (sys_signals.cpp checks the arguments).
LinuxSigaction action(int signal);
void set_action(int signal, const LinuxSigaction &action);

/// Whether the thread of `state` runs a guest signal handler at the stack pointer `sp`, for a refused clone (it reads
/// a mapping): for a handler frame it set up and has not left (ThreadSignals::handler_frames), `sp` at or below the
/// frame on the frame's alternate stack, whatever the mask (a signal chain unblocks the signal and blocks it again
/// before it calls the app's handler); or on the thread's own stack, in the frame's mapping, with the frame's signal
/// blocked right now unless the handler runs with SA_NODEFER (a handler left by siglongjmp, which restored the mask,
/// no longer counts). A handler left by longjmp may still count until the thread's next handler on that stack, and
/// with more than handler_frame_capacity nested handlers the oldest are forgotten: callers take a yes as "maybe in a
/// handler".
bool in_handler(const ThreadSignals &state, std::uint64_t sp);

/// Sends a signal to the guest thread `tid`: -ESRCH when there is none. Signal 0 only checks.
long send_to_thread(std::int32_t tid, int signal, const LinuxSiginfo &info);

/// Sends a signal to the process: to the calling thread unless it blocks it, else to a thread
/// that does not. When every thread blocks it, it waits with the process, as Linux's shared_pending:
/// for take, or for the first thread that unblocks it.
long send_to_process(int signal, const LinuxSiginfo &info);

/// A POSIX timer's signal, as Linux's send_sigqueue sends it (sys_timers.cpp): an entry of its own in the queue,
/// beside any other of the same signal; to the thread `tid`, or to the process for 0. 1 when the signal is ignored
/// and dropped, else as send_to_thread and send_to_process answer.
long send_timer_signal(std::int32_t tid, int signal, const LinuxSiginfo &info, std::int32_t timer);

/// What a timer does as one of its signals leaves the queue, for the guest's handler or a sigwait (sys_timers.cpp):
/// a periodic timer is set again, and si_overrun gets the periods that passed meanwhile. `timer` is the POSIX timer
/// whose entry it was, or -1 (a SIGALRM sets ITIMER_REAL again whatever sent it).
void timer_signal_taken(LinuxSiginfo &info, std::int32_t timer);

/// A POSIX timer's entry left a queue untaken (sys_timers.cpp): `flushed` as its signal became ignored, where a
/// periodic timer then waits for timer_settime as on Linux 6.6; else lost with the thread whose queue held it or at a
/// move into a full queue, where Linux's entry would have stayed: the timer goes on.
void timer_signal_dropped(std::int32_t timer, bool flushed);

/// After the thread's mask changed: the process's waiting signals it no longer blocks become its own.
void claim_process_signals(ThreadSignals &state);

/// At the program's end (ADR-0028, decision 5), as Linux's exit_group does: makes SIGKILL, which no
/// mask blocks, pending on every guest thread but the calling one and wakes it, with the runtime signal
/// unless it runs host code. So its waits end, and wherever it would go back to guest code it stops
/// instead (process::ended), inside a host call once the call returns.
void stop_other_threads();

/// Raises the thread's signal word and triggers the user event in its kqueue: a blocking syscall of
/// the thread wakes up, whether it sleeps on the word or in the kqueue.
void notify(ThreadSignals &state);

/// Raises only the thread's signal word, for a futex wake: it ends a futex wait, which sleeps on the
/// word, and leaves the kqueue alone.
void raise_signal_word(ThreadSignals &state);

/// The calling thread's kqueue for its waits on descriptors (ThreadSignals::wait_queue), made at the
/// first call; -1 when the host cannot make one.
int wait_queue_of(ThreadSignals &state);

/// Takes the lowest pending signal among `allowed` (a set of signals), for sigtimedwait: the
/// thread's own, then the process's; false when there is none.
bool take(ThreadSignals &state, std::uint64_t allowed, int &signal, LinuxSiginfo &info);

/// The pending signals of the calling thread, its own and the process's.
std::uint64_t pending(const ThreadSignals &state);

/// At the end of every syscall: the state of the calling guest thread, whose in_runtime the exit of
/// syscall_entry.S clears before it looks for signals to deliver (ADR-0025); null for a host thread.
ThreadSignals *at_syscall_exit();

/// The exit's slow path, when it found a deliverable signal, with the frame as the syscall leaves it
/// (x[0] the result, x[31] its first argument, which the dispatcher keeps there): delivers the
/// signals, restarting the syscall after the handler when it was interrupted and the handler has
/// SA_RESTART.
[[noreturn]] void deliver_at_syscall_exit(const apkrt_syscall_frame &frame);

/// Where a runtime signal from another thread found a guest thread, by its pc and in_runtime
/// (ADR-0025).
enum class Stopped {
    in_runtime,     // runtime code, or the syscall entry before it set in_runtime: signals wait
    in_guest_code,  // the signal context is the guest's
    returning,      // the syscall exit after it cleared in_runtime: counts as returned
    leaving_loader,  // a loader stub after its call returned: counts as back at the caller
    host_returning,  // the host call exit after it cleared in_runtime: counts as returned (ADR-0030)
};
Stopped where_stopped(std::uint64_t pc, bool in_runtime);

/// For a thread stopped `returning`: the guest's state after the syscall, as if the exit had run to
/// its end, with the slow path's SA_RESTART rule for the `deliverable` signals.
GuestContext after_syscall_exit(const ucontext_t &uc, std::uint64_t deliverable);

/// For a thread stopped `leaving_loader`: the caller's state after its call, as if the stub had run
/// to its end.
GuestContext after_loader_call(const ucontext_t &uc);

/// Switches the calling guest thread to host code (ADR-0030, A2) such that no runtime signal reaches
/// it there (A3): waits for the other threads that are on their way with one and takes it first.
void enter_host_code(ThreadSignals &state);

/// Switches the calling guest thread from host code back to `side` such that its next look at its
/// pending signals finds those that came while no runtime signal was sent to it.
void leave_host_code(ThreadSignals &state, std::uint8_t side);

/// At the start of each syscall of the calling thread, `stack` the address of its syscall frame on the guest's stack,
/// `number` the syscall and `first` its first argument: when the thread handed a fault to a guest handler that has
/// not come back, counts the call as the handler's, and writes the fault-back line when the call shows the way back:
/// it lies outside the handler's stack (the handler left by siglongjmp or a throw), or it is exit or exit_group.
/// Nothing but a load of one atomic while no thread waits for a handler. Async-signal-safe.
void check_handed_fault(std::uint64_t stack, std::uint64_t number, std::uint64_t first);

/// A signal frame's ucontext for rt_sigreturn: restores the mask, the alternate stack and the
/// guest's x18 (Darwin TSD slot 11, ADR-0020) of the calling thread and returns the registers to
/// resume. False when `address` holds no frame the syscall layer can read.
bool read_frame(std::uint64_t address, GuestContext &context);

}  // namespace apkrt::signals

/// Called by apkrt_call_guest in syscall_entry.S on a guest thread: resumes `context`, the guest
/// function's entry.
extern "C" [[noreturn]] void apkrt_call_guest_enter(const apkrt::GuestContext *context);

/// Called by apkrt_host_call's exit when it found a deliverable signal: resumes `context`, the state
/// after the host call, and delivers the signals first (ADR-0030, decision 1 and A1).
extern "C" [[noreturn]] void apkrt_host_call_deliver(const apkrt::GuestContext *context);

/// Called by apkrt_host_call and apkrt_call_guest on their way into host code: enter_host_code.
extern "C" void apkrt_settle_runtime_signals(apkrt::signals::ThreadSignals *state);
