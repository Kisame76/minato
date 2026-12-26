// The stop reason: an app that needs a second process of its own forks, and ends by a signal when it gets none; or it
// reserves more address space than it gets. Fourteen modes, one program each (STOP_REASON_MODE), which print the same
// and end with the same status on Android, where every fork gets its child, and on Minato, where none does (EAGAIN);
// only Minato's status file says why it ended (fixtures/expected/<test>.reason, read through apk-run --report):
//   fork-crash    fork(), then a store through NULL: a copy of the process refused, then a crash: second-process
//   svc-fork-crash  the same copy asked by an svc of its own in libstop-reason-svc.so, with junk in x29 and x30
//                 around it, then a store through NULL: second-process
//   handler-fork  a SIGSEGV handler that forks, as a crash reporter does to write its dump, then the default action:
//                 the crash was there before the fork, so none
//   exec-probe    popen and system of a shell command, as an app probes for su, and posix_spawn of one with a file
//                 action (which forks rather than vforks), then a store through NULL: those children would only exec
//                 another program, so none
//   fork-exit     fork(), then exit(-1): status 255, an exit, not an end by a signal, so none
//   two-signals   SIGUSR1 and SIGUSR2 pending at once and delivered in one go: SIGUSR2's handler runs first, then
//                 SIGUSR1's, which forks and then stores through NULL inside the handler: none
//   handler-left-fork  a SIGUSR1 handler (SA_NODEFER) that returns, a SIGUSR2 handler raised 64 KiB further down
//                 and left by siglongjmp, then fork() 128 KiB further down, below both their frames, then a store
//                 through NULL: no longer in a handler, second-process. Either frame, were it counted, would put the
//                 fork in a handler: the first goes only by its return (SA_NODEFER leaves its signal unblocked), the
//                 second stops counting only by siglongjmp's restored mask
//   chain-fork    a SIGSEGV handler on an alternate stack (SA_ONSTACK) that unblocks its signal and blocks it again, as
//                 a signal chain does before it hands the signal to the app's crash reporter, which forks, then the
//                 default action: in a handler on its alternate stack whatever the mask was meanwhile, so none
// The address-space modes reserve 1 PiB of anonymous memory, which no arm64 process can map (Android's, macOS's and
// iOS's address spaces are smaller): ENOMEM everywhere, as an iPhone without the increased-memory-limit entitlement
// answers Dart's 8 GiB:
//   reserve-abort  the refused reservation, then abort(): address-space
//   reserve-exit   the refused reservation, then exit(1): an exit, so none
//   file-reserve-abort  a shared mapping of 1 PiB of a memfd, refused, then abort(): not anonymous, so none
//   fork-then-reserve  fork(), then the refused reservation, then a store through NULL: the later one, address-space
//   reserve-then-fork  the refused reservation, then fork(), then a store through NULL: the later one, second-process
//   reserve-fallback-abort  the refused reservation, then one of 1 GiB that is kept, then abort(): the engine found
//                 its memory, so none
// A child, on Android, ends at once with _exit(0), and the parent waits for it, so that nothing it does shows.
#include <errno.h>
#include <setjmp.h>
#include <signal.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#ifndef STOP_REASON_MODE
#define STOP_REASON_MODE "fork-crash"
#endif

/// A fork whose child, when there is one, ends at once; the parent waits for it. Only async-signal-safe calls.
static void reap(pid_t child) {
    if (child == 0) _exit(0);
    if (child > 0) {
        int status;
        while (waitpid(child, &status, 0) < 0) {
        }
    }
}

static void fork_and_reap(void) { reap(fork()); }

#ifdef STOP_REASON_SVC
long stop_reason_svc_fork(void);
#endif

static void crash(void) {
    fflush(stdout);
    *(volatile int *)0 = 1;
}

/// An anonymous reservation of `size` bytes, PROT_NONE and MAP_NORESERVE as Dart's and Hermes' heaps; prints whether
/// it was refused with ENOMEM.
static void reserve(const char *mode, size_t size, const char *name) {
    void *const reserved = mmap(NULL, size, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    const int refused = reserved == MAP_FAILED && errno == ENOMEM;
    printf("%s: a reservation of %s %s\n", mode, name, refused ? "refused with ENOMEM" : reserved == MAP_FAILED ?
           "refused otherwise" : "kept");
}

static const size_t too_much = (size_t)1 << 50;

static void say(const char *line) {
    const ssize_t written = write(STDOUT_FILENO, line, strlen(line));
    (void)written;
}

/// two-signals' handlers: SIGUSR2's runs first, on top of SIGUSR1's frame, which is set up first and not entered yet.
static void second_signal(int signal) {
    (void)signal;
    say("two-signals: SIGUSR2's handler ran\n");
}

static void first_signal(int signal) {
    (void)signal;
    fork_and_reap();
    say("two-signals: SIGUSR1's handler forked, now a store through NULL\n");
    *(volatile int *)0 = 1;
}

/// handler-left-fork's handlers: one returns, one is left by siglongjmp.
static sigjmp_buf left;

static void returning_handler(int signal) { (void)signal; }

static void leaving_handler(int signal) {
    (void)signal;
    siglongjmp(left, 1);
}

/// raise(SIGUSR2) from 64 KiB further down the stack than the caller.
__attribute__((noinline)) static void raise_deeper(void) {
    char room[64 * 1024];
    __asm__ volatile("" : : "r"(room) : "memory");  // the array's address escapes: all of it stays on the stack
    raise(SIGUSR2);
}

/// A fork from 128 KiB further down the stack than the caller, below the frames of the handlers that ran before.
__attribute__((noinline)) static void fork_deeper(void) {
    char room[128 * 1024];
    __asm__ volatile("" : : "r"(room) : "memory");
    fork_and_reap();
}

static void handle(int signal, void (*handler)(int), int flags) {
    struct sigaction action;
    memset(&action, 0, sizeof action);
    action.sa_handler = handler;
    action.sa_flags = flags;
    sigaction(signal, &action, NULL);
}

static void crash_reporter(int signal, siginfo_t *info, void *context) {
    (void)signal;
    (void)info;
    (void)context;
    fork_and_reap();
    static const char line[] = "handler-fork: the handler forked\n";
    const ssize_t written = write(STDOUT_FILENO, line, sizeof line - 1);
    (void)written;
    // SA_RESETHAND gave SIGSEGV its default action back: the store faults again and ends the process.
}

/// chain-fork's handler: a signal chain's first handler runs with the signal unblocked, the chain blocks it again and
/// calls the app's crash reporter, which forks.
static void chained_reporter(int signal, siginfo_t *info, void *context) {
    (void)info;
    (void)context;
    sigset_t own;
    sigemptyset(&own);
    sigaddset(&own, signal);
    sigprocmask(SIG_UNBLOCK, &own, NULL);
    sigprocmask(SIG_BLOCK, &own, NULL);
    fork_and_reap();
    say("chain-fork: the handler forked on its alternate stack\n");
    // SA_RESETHAND gave SIGSEGV its default action back: the store faults again and ends the process.
}

int main(void) {
    const char *mode = STOP_REASON_MODE;
    if (strcmp(mode, "fork-crash") == 0) {
        fork_and_reap();
        printf("fork-crash: forked, now a store through NULL\n");
        crash();
#ifdef STOP_REASON_SVC
    } else if (strcmp(mode, "svc-fork-crash") == 0) {
        reap((pid_t)stop_reason_svc_fork());
        printf("svc-fork-crash: forked by its own svc, now a store through NULL\n");
        crash();
#endif
    } else if (strcmp(mode, "handler-fork") == 0) {
        struct sigaction action;
        memset(&action, 0, sizeof action);
        action.sa_sigaction = crash_reporter;
        action.sa_flags = SA_SIGINFO | SA_RESETHAND;
        sigaction(SIGSEGV, &action, NULL);
        printf("handler-fork: a store through NULL\n");
        crash();
    } else if (strcmp(mode, "exec-probe") == 0) {
        FILE *probe = popen("exit 0", "r");
        if (probe != NULL) pclose(probe);
        const int shell = system("exit 0");
        (void)shell;
        posix_spawn_file_actions_t actions;
        posix_spawn_file_actions_init(&actions);
        posix_spawn_file_actions_adddup2(&actions, STDERR_FILENO, STDERR_FILENO);
        char *const argv[] = {"sh", "-c", "exit 0", NULL};
        pid_t child = -1;
        if (posix_spawn(&child, "/system/bin/sh", &actions, NULL, argv, NULL) == 0) reap(child);
        posix_spawn_file_actions_destroy(&actions);
        printf("exec-probe: probed, now a store through NULL\n");
        crash();
    } else if (strcmp(mode, "fork-exit") == 0) {
        fork_and_reap();
        printf("fork-exit: forked, now exit(-1)\n");
        fflush(stdout);
        exit(-1);
    } else if (strcmp(mode, "two-signals") == 0) {
        handle(SIGUSR1, first_signal, 0);
        handle(SIGUSR2, second_signal, 0);
        sigset_t both;
        sigemptyset(&both);
        sigaddset(&both, SIGUSR1);
        sigaddset(&both, SIGUSR2);
        sigprocmask(SIG_BLOCK, &both, NULL);
        raise(SIGUSR1);
        raise(SIGUSR2);
        printf("two-signals: both pending, now unblocked\n");
        fflush(stdout);
        sigprocmask(SIG_UNBLOCK, &both, NULL);
        printf("two-signals: still running\n");
        return 3;
    } else if (strcmp(mode, "handler-left-fork") == 0) {
        handle(SIGUSR1, returning_handler, SA_NODEFER);
        raise(SIGUSR1);
        handle(SIGUSR2, leaving_handler, 0);
        if (sigsetjmp(left, 1) == 0) raise_deeper();
        fork_deeper();
        printf("handler-left-fork: two handlers done, forked deeper, now a store through NULL\n");
        crash();
    } else if (strcmp(mode, "chain-fork") == 0) {
        static char alternate[64 * 1024];
        stack_t stack;
        memset(&stack, 0, sizeof stack);
        stack.ss_sp = alternate;
        stack.ss_size = sizeof alternate;
        sigaltstack(&stack, NULL);
        struct sigaction action;
        memset(&action, 0, sizeof action);
        action.sa_sigaction = chained_reporter;
        action.sa_flags = SA_SIGINFO | SA_RESETHAND | SA_ONSTACK;
        sigaction(SIGSEGV, &action, NULL);
        printf("chain-fork: a store through NULL\n");
        crash();
    }
    if (strcmp(mode, "reserve-abort") == 0 || strcmp(mode, "reserve-exit") == 0 ||
        strcmp(mode, "reserve-fallback-abort") == 0) {
        reserve(mode, too_much, "1 PiB");
        if (strcmp(mode, "reserve-fallback-abort") == 0) reserve(mode, (size_t)1 << 30, "1 GiB");
        fflush(stdout);
        if (strcmp(mode, "reserve-exit") == 0) exit(1);
        abort();
    } else if (strcmp(mode, "file-reserve-abort") == 0) {
        const int file = (int)syscall(__NR_memfd_create, "stop-reason", 0);
        void *const mapped = file < 0 ? MAP_FAILED : mmap(NULL, too_much, PROT_READ, MAP_SHARED, file, 0);
        printf("%s: a memfd %s, a mapping of 1 PiB of it %s\n", mode, file < 0 ? "refused" : "made",
               mapped == MAP_FAILED ? "refused" : "kept");
        fflush(stdout);
        abort();
    } else if (strcmp(mode, "fork-then-reserve") == 0 || strcmp(mode, "reserve-then-fork") == 0) {
        const int fork_first = strcmp(mode, "fork-then-reserve") == 0;
        if (fork_first) fork_and_reap();
        reserve(mode, too_much, "1 PiB");
        if (!fork_first) fork_and_reap();
        printf("%s: forked, now a store through NULL\n", mode);
        crash();
    }
    printf("unknown mode %s\n", mode);
    return 2;
}
