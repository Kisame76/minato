// How a guest program ends the process (ADR-0019: one program per process). Every end goes through
// here, so that the runtime can report the exit status first to a descriptor the app chose
// (apkrt_report_exit_status): the app cannot wait for its own process, and devicectl's exit code
// is not reliable for a process that ends right after its start. What the run measured follows,
// to a descriptor of its own (apkrt_report_exit_measures). With a session the program's end
// leaves the process to the session's end handler (ADR-0028, decision 5).
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

namespace apkrt::process {

/// The program's end through exit_group, with its last thread or by linker64's failure: reports
/// `status` and the measures; then, with a session, has every other guest thread stop, calls the
/// end handler on the calling thread and stops it; without one, ends the process with `status` as
/// exit() does. An end that comes after another one only stops the calling thread.
[[noreturn]] void end(int status);

/// Whether the program has ended with a session: a guest thread then stops (stop()) where it would go
/// back to guest code, instead of delivering signals.
bool ended();

/// Stops the calling thread for good: it blocks every signal, sleeps, and never runs guest code again.
[[noreturn]] void stop();

/// Where to report the exit status, as decimal text and a newline; -1 for nowhere.
void report_exit_status_to(int descriptor);

/// Where to report the measures after the status, as apkrt_report_exit_measures says; -1 for nowhere.
void report_exit_measures_to(int descriptor);

/// The program starts (apkrt_start_program): takes what the measures need from its start, the
/// clock, the process's start time and on iOS the memory available, since a signal handler at the
/// end could not take them. Without it the end reports no measures.
void program_starts();

/// Reports 128 + the Linux signal `signal`, as a shell shows a process that the signal ends, and the
/// measures; for the caller that ends it by the signal next. Safe in a signal handler: it only calls
/// write(), the clock and task_info.
void report_death_by(int signal);

/// SIGKILL to the guest's own process, which nothing catches, blocks or ignores (ADR-0028, changed 2026-10-07):
/// Linux ends every thread at once, so the calling thread ends the program right in its syscall. With a session as
/// end() does, with 128 + 9 as a shell shows the kill, so that the app goes back to its library; without one by the
/// host's SIGKILL after the report, as when a signal's default action ends the process.
[[noreturn]] void killed();

/// A crash names its cause (ADR-0032 decision 8): when a guest kills its own process -- kill/tgkill/tkill of itself
/// with `signal` (always SIGKILL, the only self-signal the runtime ends the process on; Process.killProcess and a
/// Crashlytics NDK re-raise reach it too) -- records, before the kill, a bounded async-signal-safe line
/// "killed itself with signal <N> (<name>)\n" and up to 8 frames of the caller's guest frame-pointer chain from
/// `caller_fp` (x29 at the syscall), each as "#<n> <library>+0x<offset>\n". report_status appends the record to the
/// last-session status after the bare exit number, so an app whose process ended "without a status" still shows the
/// cause. Privacy (crash_report.h): only an engine/Android/Minato library appears by name, any other as "app library
/// N"; an address in no loaded guest image (a rewriter stub lies below every image) is a bare "0x<address>", never a
/// foreign .so offset. Called in the syscall's normal context, so it may allocate for the lookup; the later append is
/// only a write(). A second call (another thread racing to self-kill) is ignored: the first record stands.
void note_self_kill(int signal, std::uint64_t caller_fp);

/// A crash names its cause (ADR-0032 decision 8), the fatal-signal half: at the terminal point of a guest fatal signal
/// -- after ART's fault manager and every guest handler have declined (signals.cpp, right before die_by) -- records a
/// bounded, ASYNC-SIGNAL-SAFE record: "signal: <N> (<name>)", "code: <C>", "fault: 0x<addr>", "pc: <frame>", "lr:
/// <frame>", then up to 8 "#<n> <frame>" of the guest frame-pointer chain from `frame_pointer`. A
/// frame is "<library>+0x<offset>" (guest vaddr) for a listed engine/Android/Minato library, "app library N+..." for
/// any other (privacy), "0x<addr>" for an address in no module (crash_report.h). `code` is the Linux si_code and
/// `fault_address` the faulting address (both 0 for a non-fault terminating signal through deliver_pending). Uses only
/// the lock-free module registry (register_module) and a fault-safe backtrace, so no allocation and no lock the
/// faulting thread may hold; report_status appends it after the bare 128 + signal number. The first cause recorded
/// wins (it shares the self-kill record's slot: a process dies of one cause).
void note_signal(int signal, int code, std::uint64_t fault_address, std::uint64_t pc, std::uint64_t lr,
                 std::uint64_t frame_pointer);

/// What a refused clone that would have made a new process was (sys_threads.cpp), for the stop reason.
enum class ProcessClone {
    counted,     // a copy of the process that would go on running the app's code (a fork), outside a signal handler
    in_handler,  // asked in a guest signal handler: a crash reporter forks to write its dump
    exec_path,   // vfork, CLONE_VM, or bionic's posix_spawn or system: the child would only exec another program
    unsure,      // the caller could not be told: never counted
};

/// The stop reason (the status file's reason line, version 1): notes a refused process clone of kind `kind`.
/// When the program then dies by a signal (stop_reason_applies) at most stop_reason_window_ns after the last counted
/// one, report_status writes "reason: second-process\n" as the status file's last line, after the bare number and the
/// crash record. An exit never gets it, whatever its status (exit(-1) after a failed fork is 255); a death by a
/// signal does, also where the runtime reports it as 128 + the signal itself (exit_by_signal, killed with a
/// session). In a real session (MINATO_LOADER_LOG, read here, in the syscall's normal context), the end also writes
/// one line naming the decision and the counts:
/// "I/apkrt   : stop reason <second-process|none>: process clones refused <C> counted, <H> in a signal handler,
/// <E> on an exec path, <U> unsure; the last counted <T> ms before the end; status <S>" ("none counted" for C = 0).
/// Safe from any thread.
void note_refused_process_clone(ProcessClone kind);

/// How long before the end the last counted refusal may be for the reason: code that cannot go on without its child
/// fails right after the refusal; a crash long after a fork at the start is likely something else.
constexpr std::uint64_t stop_reason_window_ns = 10'000'000'000;

/// Whether an end carries the stop reason second-process: a death by a signal (`signaled`), with `counted` refusals
/// counted, the last at `last_counted_ns`, at most stop_reason_window_ns before `now_ns` (CLOCK_MONOTONIC). Only
/// arithmetic, for a signal handler and for tests.
bool stop_reason_applies(bool signaled, std::uint32_t counted, std::uint64_t last_counted_ns, std::uint64_t now_ns);

/// The smallest anonymous reservation of address space the stop reason address-space looks at: Dart's VM reserves
/// about 8 GiB at start, Hermes 3 GiB, and an install without the increased-memory-limit entitlement has 7.84 GiB in
/// all on iOS.
constexpr std::uint64_t reservation_watched_bytes = std::uint64_t{1} << 30;

/// The stop reason address-space (the status file's reason line, version 6): notes an anonymous mmap of `length`
/// bytes (sys_memory.cpp), `refused` when the host answered ENOMEM, else kept. Below reservation_watched_bytes it does
/// nothing. A refusal counts from now on and, in a real session (MINATO_LOADER_LOG), leaves one line, "W/apkrt: address
/// space refused: anonymous reservation of <N> MiB (ENOMEM)" (eight in a process, then "W/apkrt: address space
/// refused: more not logged"); a kept one clears every refusal before it, as the engine then found its memory. When
/// the program then dies by a signal at most stop_reason_window_ns after the last refusal still counted, and that
/// refusal came after the last counted refused process clone, report_status writes "reason: address-space\n" instead
/// of second-process; the end's log
/// line (note_refused_process_clone) adds "; reservations of 1 GiB or more refused <A>, <K> cleared by a later kept
/// one; the last counted <R> ms before the end". Safe from any thread.
void note_anonymous_reservation(std::uint64_t length, bool refused);

/// Forgets the noted refusals, process clones and reservations, for tests.
void forget_refused_process_clones();

/// For an app's log, the guest's callers of exit_group with a `status` other than 0, which no Android log names, so
/// that an app that ends itself with an error status shows where (a Python SystemExit is Py_Exit's exit): one line,
/// "W/apkrt   : exit_group(<status>) from <symbol>+<offset> (<image>) <- ...", up to `limit` frames up the guest's
/// frame-pointer chain from `frame_pointer` (x29); empty for status 0.
std::string exit_callers(int status, std::uint64_t frame_pointer, int limit = 8);

/// The last 16 paths the guest's lookups failed on (a missing file, a denied one, a component that is no directory),
/// for the log of an app that ends itself with an error status after a file it needed was not there, whose own
/// message nobody reads (a Python without its stdlib exits with 1 and an error on a pipe). `syscall` names the call
/// ("openat"), `path` is the guest's path, `error` the Linux errno; other errors are not kept, and the same call on the
/// same path again in a row is kept once. A path is cut to 159 characters. Safe from any thread.
void note_failed_path(const char *syscall, const std::string &path, int error);

/// "W/apkrt   : failed path: <syscall> <path> <ENOENT|EACCES|ENOTDIR>\n" for each kept path, oldest first; empty
/// for none.
std::string failed_paths_lines();

/// Forgets the kept paths, for tests.
void forget_failed_paths();

/// What the guest writes to its descriptor 1 or 2 (write, writev), the last 4 KiB of it, for the log of an app that
/// ends itself with an error status: Android sends both to /dev/null for an app, so a Python's traceback or a runtime's
/// last words are lost there, and here they are only logged at the exit, never changed on their way. `fd` other than 1
/// or 2 is ignored. Safe from any thread.
void note_output(int fd, const char *data, std::size_t length);

/// "W/apkrt   : stderr: <line>\n" for each non-empty line of the kept output, oldest first (a first line the 4 KiB cut
/// is dropped; non-printable bytes show as '?', a carriage return is dropped); empty for none.
std::string output_lines();

/// Forgets the kept output, for tests.
void forget_output();

/// The last non-empty line of the kept output, its bytes as written (no newline), into out[0..cap) with a terminator;
/// its length, 0 for none or when another thread holds the output (try_lock), so a signal handler may call it. A line
/// longer than cap - 1 bytes is cut to its start.
std::size_t last_output_line(char *out, std::size_t cap);

/// exit_group's note before end(): in an app process (one with a session, as the Zygote line), exit_callers' line to
/// stderr for a status other than 0, and the failed paths' and the kept output's lines after it.
void note_exit(int status, std::uint64_t frame_pointer);

/// Reports `status` and the measures and ends the process with the status, keeping the low 8 bits as
/// Linux does.
[[noreturn]] void exit(int status);

/// Ends the process as the Linux signal `signal` does where the runtime itself ends it for the signal (a default
/// action of a signal iOS has none of, rt_sigreturn without a frame): exit() with 128 + `signal`, which the stop
/// reason reads as a death by the signal, not as an exit with that status.
[[noreturn]] void exit_by_signal(int signal);

}  // namespace apkrt::process
