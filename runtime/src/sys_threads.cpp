// Thread syscalls of the Linux syscall layer (M2 step 5c, ARCHITECTURE.md 4.5): clone for new
// threads, as bionic's pthread_create uses it, and the thread IDs. Processes cannot be cloned: iOS
// has no fork (F11), and a process clone fails with EAGAIN, as on a device that can make no new process.
#include "crash_report.h"
#include "dl.h"
#include "guest_context.h"
#include "process_exit.h"
#include "signals.h"
#include "syscalls.h"
#include "threads.h"

#include "APKRuntime/apkrt.h"

#include <dlfcn.h>
#include <mach/mach.h>
#include <pthread.h>
#include <unistd.h>

#include <cstring>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

namespace apkrt::sys {
namespace {

// include/uapi/linux/sched.h
constexpr std::uint64_t clone_vm = 0x100, clone_fs = 0x200, clone_files = 0x400, clone_sighand = 0x800,
                        clone_vfork = 0x4000, clone_thread = 0x10000, clone_settls = 0x80000,
                        clone_parent_settid = 0x100000, clone_child_cleartid = 0x200000,
                        clone_child_settid = 0x1000000;
constexpr std::uint64_t thread_flags = clone_vm | clone_fs | clone_files | clone_sighand | clone_thread;

void *start_child(void *argument) {
    auto *thread = static_cast<threads::GuestThread *>(argument);
    // The host thread takes the comm the child got from its creator, as its own threads' names show.
    if (const auto name = threads::comm(thread->tid)) ::pthread_setname_np(name->c_str());
    threads::run(
        *thread, [](void *child) { signals::resume(static_cast<threads::GuestThread *>(child)->start); },
        thread);
    delete thread;
    return nullptr;
}

void put(char *out, std::size_t cap, std::size_t &at, std::string_view text) {
    for (const char c : text)
        if (at < cap) out[at++] = c;
}

void put_hex(char *out, std::size_t cap, std::size_t &at, std::uint64_t value) {
    char digits[16];
    int count = 0;
    do {
        digits[count++] = "0123456789abcdef"[value & 0xf];
        value >>= 4;
    } while (value != 0);
    while (count > 0) put(out, cap, at, std::string_view(&digits[--count], 1));
}

/// A refused clone as an own line the device readers keep (the "W/apkrt:" tag form): which case, the flags, and
/// where the guest asked (the instruction after its svc and its lr, each "app library N+0x..", never an app
/// library's name: crash::format_frame), so that one start tells a process from a call outside our veneers.
void report_refused(std::string_view why, std::uint64_t flags, std::uint64_t pc, std::uint64_t lr) {
    char line[256];
    constexpr std::size_t cap = sizeof line - 1;  // room for the newline
    std::size_t at = 0;
    put(line, cap, at, "W/apkrt: clone refused (");
    put(line, cap, at, why);
    put(line, cap, at, ") flags 0x");
    put_hex(line, cap, at, flags);
    put(line, cap, at, " at ");
    crash::format_frame(line, cap, at, pc, crash::resolve_registered(pc, nullptr));
    put(line, cap, at, " lr ");
    crash::format_frame(line, cap, at, lr, crash::resolve_registered(lr, nullptr));
    line[at++] = '\n';
    static_cast<void>(::write(STDERR_FILENO, line, at));
}

/// Where a code address of the guest lies (`address` - 1, so that a return address names its call), among the loaded
/// `objects`: in none of them, or in linker64 (unknown), in another library or the program (app), in bionic's libc.so
/// (libc), or in libc's posix_spawn, posix_spawnp or system (spawn), which fork a copy of the process only to exec
/// another program in it at once (bionic's spawn.cpp, system.cpp; runtime/bionic/CMakeLists.txt keeps posix_spawn's
/// own frame). Only libc's symbols are read: an app's library may have a symbol table no lookup should walk.
enum class Code { unknown, app, libc, spawn };

Code code_at(const std::vector<dl::MappedObject> &objects, std::uint64_t address) {
    const std::uint64_t target = address - 1;
    for (const auto &object : objects) {
        if (target < object.image_begin || target >= object.image_end) continue;
        const auto slash = object.path.rfind('/');
        const std::string_view file =
            std::string_view(object.path).substr(slash == std::string::npos ? 0 : slash + 1);
        if (file == "linker64") return Code::unknown;
        if (file != "libc.so" && file != "libc-bigregions.so") return Code::app;
        Dl_info info{};
        if (dl::name_address(reinterpret_cast<const void *>(target), &info) == 0 || info.dli_sname == nullptr) {
            return Code::libc;
        }
        const std::string_view name = info.dli_sname;
        return name == "posix_spawn" || name == "posix_spawnp" || name == "system" ? Code::spawn : Code::libc;
    }
    return Code::unknown;
}

/// What a refused clone that would make a new process was, for the stop reason (process_exit.h ProcessClone):
/// vfork and CLONE_VM are the exec path; a copy of the process asked in a guest signal handler is a crash reporter's.
/// Otherwise the svc's own place decides. An svc in the app's own code (or any library but libc) cannot be bionic's
/// posix_spawn or system: counted at once, without a look at its frames, which such code need not keep. An svc in
/// libc: its callers are followed (lr, then the frame records from x29) only while they stay in libc; posix_spawn,
/// posix_spawnp or system on the way is the exec path, the first caller outside libc makes it counted. Unsure when an
/// address on the way is in no library the loader can name (a veneer, junk), when the chain ends inside libc
/// (unreadable, or longer than 10 addresses), or when the loader's lock is busy.
process::ProcessClone process_clone_kind(std::uint64_t flags, const GuestContext *start) {
    using Kind = process::ProcessClone;
    if ((flags & (clone_vm | clone_vfork)) != 0) return Kind::exec_path;
    if (start == nullptr) return Kind::unsure;
    if (signals::in_handler(signals::current(), start->sp)) return Kind::in_handler;
    const std::unique_lock loader(dl::lock(), std::try_to_lock);
    if (!loader.owns_lock()) return Kind::unsure;
    const auto objects = dl::mapped_objects();
    switch (code_at(objects, start->pc)) {  // pc is the instruction after the svc: pc - 1 lies in the svc
        case Code::unknown:
            return Kind::unsure;
        case Code::app:
            return Kind::counted;
        case Code::spawn:
            return Kind::exec_path;
        case Code::libc:
            break;
    }
    // The svc's caller (lr; a leaf in assembly, as bionic's syscall() is, keeps no record of its own), then the frame
    // records up from x29, read without a fault.
    std::uint64_t callers[10] = {start->x[30]};
    int count = 1;
    std::uint64_t frame = start->x[29];
    while (count < 10 && frame != 0 && frame % 8 == 0) {
        std::uint64_t record[2] = {0, 0};
        vm_size_t read = 0;  // vm_read_overwrite: iOS's SDK has no mach_vm.h
        if (::vm_read_overwrite(::mach_task_self(), static_cast<vm_address_t>(frame), sizeof record,
                                reinterpret_cast<vm_address_t>(record), &read) != KERN_SUCCESS ||
            read != sizeof record || record[1] == 0) {
            break;
        }
        callers[count++] = record[1];
        if (record[0] <= frame || record[0] - frame > (1u << 20)) break;  // a chain goes up the stack, not far
        frame = record[0];
    }
    for (int index = 0; index < count; ++index) {
        switch (code_at(objects, callers[index])) {
            case Code::unknown:
                return Kind::unsure;
            case Code::app:
                return Kind::counted;  // the first caller outside libc: no spawn in between
            case Code::spawn:
                return Kind::exec_path;
            case Code::libc:
                break;
        }
    }
    return Kind::unsure;
}

}  // namespace

long sys_clone(const apkrt_syscall_frame &frame, std::uint64_t flags, std::uint64_t stack, std::uint64_t parent_tid,
               std::uint64_t tls, std::uint64_t child_tid) {
    auto start = context_at_syscall(frame);
    if ((flags & thread_flags) != thread_flags || (flags & clone_vfork) != 0) {
        // iOS has no fork (F11). Android never answers ENOSYS here: its seccomp filter lets every app call clone,
        // and the kernel's answer when it can make no new process is EAGAIN, a failure programs handle.
        const std::string_view why = (flags & clone_vfork) != 0 ? "vfork"
                                     : (flags & clone_vm) != 0  ? "process with CLONE_VM"
                                                                : "fork";
        report_refused(why, flags, start ? start->pc : 0, start ? start->x[30] : frame.x[30]);
        // A clone of a thread with a flag missing is no process: only a new process counts for the stop reason.
        if ((flags & clone_thread) == 0) {
            process::note_refused_process_clone(process_clone_kind(flags, start.has_value() ? &*start : nullptr));
        }
        return -linux_errno::eagain;
    }
    if (!start) {
        report_refused("outside a syscall veneer", flags, 0, frame.x[30]);
        return -linux_errno::enosys;
    }
    start->x[0] = 0;  // the child's result
    if (stack != 0) start->sp = stack;

    auto *thread = new threads::GuestThread{};
    thread->tid = threads::new_tid();
    thread->start = *start;
    thread->thread_pointer = (flags & clone_settls) ? tls : reinterpret_cast<std::uint64_t>(apkrt_get_guest_tls());
    thread->x18 = apkrt_get_guest_x18();  // the child starts with the parent's registers, x18 included
    if (flags & clone_child_cleartid) thread->clear_child_tid = child_tid;
    // The child's signal mask is the parent's; its alternate signal stack is none (CLONE_VM). Its nice value and its
    // comm are the parent's (copy_process copies the task, comm included).
    thread->signals.mask.store(signals::current().mask.load());
    signals::claim_process_signals(thread->signals);
    if (const threads::GuestThread *parent = threads::current()) {
        thread->nice.store(parent->nice.load());
        if (const auto name = threads::comm(parent->tid)) name->copy(thread->comm.data(), thread->comm.size() - 1);
    }
    // Both IDs are written before the child runs; it shares the parent's memory.
    if (flags & clone_parent_settid) *as_pointer<std::int32_t>(parent_tid) = thread->tid;
    if (flags & clone_child_settid) *as_pointer<std::int32_t>(child_tid) = thread->tid;
    threads::add(*thread);
    const std::int32_t tid = thread->tid;  // the child may be gone before pthread_create returns

    pthread_attr_t attributes;
    pthread_attr_init(&attributes);
    pthread_attr_setdetachstate(&attributes, PTHREAD_CREATE_DETACHED);
    pthread_t host;
    const int error = pthread_create(&host, &attributes, start_child, thread);
    pthread_attr_destroy(&attributes);
    if (error != 0) {
        threads::forget(*thread);
        delete thread;
        return -linux_errno::eagain;
    }
    return tid;
}

long sys_set_tid_address(std::uint64_t address) {
    threads::GuestThread *thread = threads::current();
    if (thread == nullptr) return ::getpid();
    thread->clear_child_tid = address;
    return thread->tid;
}

long sys_gettid() {
    const threads::GuestThread *thread = threads::current();
    return thread != nullptr ? thread->tid : ::getpid();
}

}  // namespace apkrt::sys
