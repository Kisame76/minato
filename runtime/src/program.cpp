// Starts a guest program (ADR-0019, ADR-0021, ADR-0028): one program per process, on a thread of its
// own, so the caller keeps its thread. The caller maps the program's container, whose relocations run
// no guest code, and builds its Linux start stack; the thread runs below it, on the same stack. For a
// dynamic program the thread does in-process what linker64 does (dl.h): the libraries are loaded and
// linked, with their ifunc resolvers, libc.so sets up the main thread and its static TLS
// (__apkrt_start_main_thread), the TLS relocations follow, then the constructors of the libraries and
// the program, then the program from its entry point. So all guest code runs on the program's thread,
// its first guest thread (threads.h). The program ends with exit_group or with its last thread
// (process_exit.h).
#include "APKRuntime/apkrt.h"
#include "APKRuntime/guest_interface.h"

#include "crash_report.h"
#include "descriptors.h"
#include "dl.h"
#include "environment.h"
#include "gaps.h"
#include "guest_call.h"
#include "heap_window_hold.h"
#include "install_sources.h"
#include "loader.h"
#include "proc.h"
#include "process_exit.h"
#include "sockets.h"
#include "stall_watchdog.h"
#include "syscall_frame.h"
#include "threads.h"

#include <pthread.h>
#include <sys/mman.h>
#include <unistd.h>

#include <cstdio>
#include <cstring>
#include <exception>
#include <filesystem>
#include <format>
#include <mutex>
#include <utility>

namespace {

using apkrt::loader::LoadError;

/// Linux gives the main thread 8 MiB (RLIMIT_STACK) and a guard page below it.
constexpr std::size_t stack_size = 8 << 20;
constexpr std::size_t guard_size = 16 << 10;

/// What the program thread needs. It is never freed.
struct Start {
    bool dynamic = false;
    std::filesystem::path container;
    apkrt::loader::Image image{};
    std::uint64_t entry = 0;
    std::uint64_t stack_pointer = 0;
    std::string name;  // the program file's name, which Linux's exec gives the main thread
};

/// Runs on the program thread as its first guest thread, and never returns: the program starts.
void enter_program(void *argument) {
    auto &start = *static_cast<Start *>(argument);
    if (start.dynamic) {
        // argc, argv and envp from the start stack, as linker64 finds them.
        auto *const words = reinterpret_cast<std::uint64_t *>(start.stack_pointer);
        const auto argc = static_cast<int>(words[0]);
        auto **const argv = reinterpret_cast<char **>(words + 1);
        char **const envp = argv + argc + 1;
        apkrt::dl::load_program(start.container, start.image, argv, envp);
        apkrt::loader::set_interpreter_base(start.stack_pointer, apkrt::dl::interpreter_base());
        apkrt::loader::set_vdso(start.stack_pointer, apkrt::dl::vdso_header());
        if (auto *start_main_thread = apkrt::dl::start_main_thread()) {
            auto guest_start = apkrt::dl::guest_start(reinterpret_cast<void *>(start.stack_pointer));
            if (apkrt::call_guest(start_main_thread, &guest_start) != 0) {
                static const char message[] = "apkrt: too many objects with TLS for the main thread\n";
                static_cast<void>(::write(STDERR_FILENO, message, sizeof message - 1));
                apkrt::process::exit(127);
            }
        }
        apkrt::dl::finish_start(argc, argv, envp);  // the constructors get them as well
    }
    apkrt::signals::enter_guest(start.entry, start.stack_pointer);
}

void *program_thread(void *argument) {
    // The islands of converted code keep the guest thread pointer in TSD slot 6 and x18 in slot 11
    // (ADR-0019, ADR-0020). A new thread must start with both empty: the program's libc sets the
    // thread pointer (msr TPIDR_EL0 becomes an island that writes it), and x18 starts as 0, as
    // Linux's start_thread clears every register.
    if (const char *slot = apkrt::threads::used_guest_slot()) {
        const auto message = std::format("apkrt: {} is already in use on the program thread\n", slot);
        static_cast<void>(::write(STDERR_FILENO, message.data(), message.size()));
        apkrt::process::exit(127);
    }
    // Linux's exec gives the main thread the program file's name as its comm, at most 15 characters (TASK_COMM_LEN),
    // which prctl(PR_GET_NAME) reads as /proc/self/status's Name does, until the program names the thread itself.
    const std::string &program = static_cast<Start *>(argument)->name;
    static apkrt::threads::GuestThread first;
    first.tid = ::getpid();  // on Linux the first thread's ID is the process ID
    program.copy(first.comm.data(), first.comm.size() - 1);
    apkrt::threads::add(first);
    ::pthread_setname_np(program.substr(0, 15).c_str());
    apkrt::proc::set_main_thread(::pthread_self(), program);
    apkrt::threads::run(first, enter_program, argument);
    return nullptr;  // the first thread ended with SYS_exit; the process lives on with the others
}

std::vector<std::string> strings(const char *const list[]) {
    std::vector<std::string> result;
    for (; list != nullptr && *list != nullptr; ++list) result.emplace_back(*list);
    return result;
}

/// Maps the program and its stack and starts its thread; throws LoadError when it cannot.
void launch(const char *container_path, const char *const argv[], const char *const envp[]) {
    // The program's 0, 1 and 2 are duplicates of the starter's (ADR-0027).
    apkrt::descriptors::adopt_standard_descriptors();
    const auto image = apkrt::loader::load(container_path);
    const auto &info = *image.info;
    const bool is_static = (info.flags & APK_CONTAINER_STATIC) != 0;
    auto *start = new Start{};
    start->dynamic = !is_static;
    start->container = container_path;
    start->image = image;
    if (is_static) apkrt::loader::relocate(image);  // no ifunc resolvers: bionic's static start runs them

    void *const mapping = ::mmap(nullptr, stack_size + guard_size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (mapping == MAP_FAILED) throw LoadError(std::format("no memory for the stack: {}", std::strerror(errno)));
    if (::mprotect(mapping, guard_size, PROT_NONE) != 0) {
        throw LoadError(std::format("cannot protect the stack guard: {}", std::strerror(errno)));
    }
    const std::span stack(static_cast<std::byte *>(mapping) + guard_size, stack_size);

    const apkrt::loader::StartInfo start_info{
        .arguments = strings(argv),
        .environment = apkrt::environment::at_start(strings(envp)),
        .program_headers = std::span(reinterpret_cast<const std::byte *>(image.bias + info.phdr),
                                     std::size_t{info.phnum} * info.phentsize),
        .program_header_count = info.phnum,
        .bias = image.bias,
        .entry = image.bias + info.entry,
        .static_program = is_static,
    };
    start->entry = start_info.entry;
    start->stack_pointer = apkrt::loader::build_start_stack(start_info, stack);
    // /proc/self/maps and /proc/self/stat show the stack as Linux's exec sets it up.
    const auto stack_low = reinterpret_cast<std::uint64_t>(stack.data());
    apkrt::proc::set_main_stack(stack_low, stack_low + stack.size(), start->stack_pointer);
    // ... and a fault's line which of it sp still had (crash_report.h write_fault_site_line's sp-main).
    apkrt::crash::note_main_stack(stack_low, stack_low + stack.size(), guard_size);
    if (argv != nullptr && argv[0] != nullptr) {
        start->name = std::filesystem::path(argv[0]).filename().string();
        apkrt::proc::set_executable(argv[0]);
    }

    // The thread's own frames go below the start stack, on whole pages of the same mapping.
    const auto page = static_cast<std::uint64_t>(::getpagesize());
    const auto base = reinterpret_cast<std::uint64_t>(stack.data());
    const auto top = start->stack_pointer & ~(page - 1);
    pthread_attr_t attributes;
    ::pthread_attr_init(&attributes);
    if (const int error = ::pthread_attr_setstack(&attributes, stack.data(), top - base); error != 0) {
        throw LoadError(std::format("cannot give the program thread its stack: {}", std::strerror(error)));
    }
    ::pthread_attr_setdetachstate(&attributes, PTHREAD_CREATE_DETACHED);
    pthread_t thread;
    if (const int error = ::pthread_create(&thread, &attributes, program_thread, start); error != 0) {
        throw LoadError(std::format("cannot create the program thread: {}", std::strerror(error)));
    }
    ::pthread_attr_destroy(&attributes);
    // A Java app's gaps up front (gaps.h): its dex files against framework.jar's list, on a helper thread.
    apkrt::gaps::start(start_info.arguments, start_info.environment);
}

}  // namespace

namespace {
// Whether a start was tried: a second start would run over the first one's loader state and first thread, also after
// a start that failed halfway; and what the host set for the process stays from then on (apkrt_set_internet). The
// mutex orders a setting against a start on another thread.
std::mutex start_mutex;
bool start_tried = false;
}  // namespace

extern "C" int apkrt_set_internet(int granted) {
    const std::lock_guard hold(start_mutex);
    if (start_tried) return -1;
    apkrt::sockets::set_internet(granted != 0);
    return 0;
}

extern "C" int apkrt_set_install_sources(int granted) {
    const std::lock_guard hold(start_mutex);
    if (start_tried) return -1;
    apkrt::install_sources::set(granted != 0);
    return 0;
}

extern "C" int apkrt_start_program(const char *container_path, const char *const argv[], const char *const envp[],
                                   char *error, size_t error_size) {
    bool tried;
    {
        const std::lock_guard hold(start_mutex);
        tried = std::exchange(start_tried, true);
    }
    if (tried) {
        if (error != nullptr && error_size > 0) {
            std::snprintf(error, error_size, "a program was started in this process already: one program per process");
        }
        return -1;
    }
    apkrt::process::program_starts();  // the measures' start (apkrt_report_exit_measures)
    apkrt::stall::start_thread();      // the stall watchdog's daemon: no first frame / stopped presenting -> dump
    // Before the guest's libc fills the address space: ART's heap window keeps its place (heap_window_hold.h).
    apkrt::sys::heap_window_hold::reserve(container_path);
    try {
        launch(container_path, argv, envp);
        return 0;
    } catch (const std::exception &failure) {
        if (error != nullptr && error_size > 0) std::snprintf(error, error_size, "%s", failure.what());
        return -1;
    }
}

extern "C" int apkrt_run_program(const char *container_path, const char *const argv[], const char *const envp[],
                                 char *error, size_t error_size) {
    if (apkrt_start_program(container_path, argv, envp, error, error_size) != 0) return -1;
    // The program's end ends the process, or goes to the session's end handler.
    for (;;) ::pause();
}
