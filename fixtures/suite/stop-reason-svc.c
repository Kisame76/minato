// libstop-reason-svc.so, stop-reason-test's library (mode svc-fork-crash): a copy of the process asked by the
// library's own svc, as protection code in an app library does it, without bionic's fork(). Around the call the frame
// pointer is junk and the link register a stale return address into libc's getpid, as an earlier call leaves it: its
// callers lead into libc and end there, so only the svc's own place says that the app asked.
#include <signal.h>
#include <sys/syscall.h>
#include <unistd.h>

/// clone(SIGCHLD) by its own svc: the child's ID in the parent, 0 in the child, -errno on a failure.
long stop_reason_svc_fork(void) {
    register long x0 __asm__("x0") = SIGCHLD;
    register long x8 __asm__("x8") = __NR_clone;
    const long stale = (long)&getpid + 4;
    // x30 first: the compiler may have put `stale` in x29.
    __asm__ volatile(
        "stp x29, x30, [sp, #-16]!\n"
        "mov x30, %[stale]\n"
        "mov x29, #0x2a\n"
        "mov x1, #0\n"
        "mov x2, #0\n"
        "mov x3, #0\n"
        "mov x4, #0\n"
        "svc #0\n"
        "ldp x29, x30, [sp], #16\n"
        : "+r"(x0)
        : "r"(x8), [stale] "r"(stale)
        : "x1", "x2", "x3", "x4", "memory");
    return x0;
}
