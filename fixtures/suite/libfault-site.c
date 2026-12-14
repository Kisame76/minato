// fault-site-test's library: a byte read through a table's base and an index, as an engine reads a table, kept out of
// line so that the faulting load lies in this library (the x18 variant is in libfault-site-x18.S). And the engine's own
// SIGSEGV handler, as an engine's crash reporter installs one (libfault-site.h).
#include "libfault-site.h"

#include <fcntl.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

__attribute__((noinline)) unsigned char fault_site_read(const unsigned char *base, unsigned long index) {
    return base[index];
}

// A number one of the runtime's functions returned (lseek's new offset, 0x10470), used as the address of a record
// whose 64-bit field at +0x408 it reads, as an app's start did: the fault-site line's base-from names the function.
// The load is written out, so that its base register holds the number and its offset is 0x408.
__attribute__((noinline)) double fault_site_read_returned(void) {
    const int fd = open("fault-site-returned", O_RDWR | O_CREAT | O_TRUNC, 0600);
    if (fd < 0) return -1.0;
    unlink("fault-site-returned");
    const off_t at = lseek(fd, 0x10470, SEEK_SET);
    double field;
    __asm__ volatile("ldr %d0, [%1, #0x408]" : "=w"(field) : "r"(at) : "memory");
    close(fd);
    return field;
}

// The same read through a size the runtime told in a struct, not as a return: fstat's st_size of a file of 0x10470
// bytes. base-from names fstat's st_size.
__attribute__((noinline)) double fault_site_read_sized(void) {
    const int fd = open("fault-site-sized", O_RDWR | O_CREAT | O_TRUNC, 0600);
    if (fd < 0) return -1.0;
    unlink("fault-site-sized");
    struct stat status;
    if (ftruncate(fd, 0x10470) != 0 || fstat(fd, &status) != 0) return -1.0;
    double field;
    __asm__ volatile("ldr %d0, [%1, #0x408]" : "=w"(field) : "r"(status.st_size) : "memory");
    close(fd);
    return field;
}

// What an app's library may do before its fault, for the fault-history line ("history"): /proc/self/maps opened and
// read, a /dev file that is not there, the library's own file (`own_file`) opened, read and mapped, an APK of the
// app's (`apk`, made here) written, read at an offset, mapped and removed, and getppid last (bionic answers getpid
// from its cache, without a syscall). 0, or the number of the step that failed.
__attribute__((noinline)) int fault_site_touch_files(const char *own_file, const char *apk) {
    char buffer[64];
    int fd = open("/proc/self/maps", O_RDONLY);
    if (fd < 0 || read(fd, buffer, sizeof buffer) != (ssize_t)sizeof buffer) return 1;
    close(fd);
    if (open("/dev/fault-site-none", O_RDONLY) >= 0) return 2;
    fd = open(own_file, O_RDONLY);
    if (fd < 0 || read(fd, buffer, sizeof buffer) != (ssize_t)sizeof buffer) return 3;
    void *mapped = mmap(NULL, 4096, PROT_READ, MAP_PRIVATE, fd, 0);
    if (mapped == MAP_FAILED) return 4;
    munmap(mapped, 4096);
    close(fd);
    fd = open(apk, O_RDWR | O_CREAT | O_TRUNC, 0600);
    memset(buffer, 'k', sizeof buffer);
    if (fd < 0 || write(fd, buffer, sizeof buffer) != (ssize_t)sizeof buffer) return 5;
    if (pread(fd, buffer, 16, 32) != 16) return 6;
    mapped = mmap(NULL, 4096, PROT_READ, MAP_PRIVATE, fd, 0);
    if (mapped == MAP_FAILED) return 7;
    munmap(mapped, 4096);
    close(fd);
    unlink(apk);
    return getppid() >= 0 ? 0 : 8;
}

static struct sigaction engine_old;
static int engine_ending;
static unsigned char engine_stack[64 * 1024];

static void say(const char *text) {
    (void)write(STDOUT_FILENO, text, strlen(text));
}

static void engine_handler(int number, siginfo_t *info, void *raw) {
    say(number == SIGSEGV && (unsigned long)info->si_addr == 0x1087b ? "engine handler: signal 11 at 0x1087b\n"
                                                                     : "engine handler: another signal\n");
    switch (engine_ending) {
        case FAULT_SITE_RETURN:
            sigaction(SIGSEGV, &engine_old, NULL);
            return;
        case FAULT_SITE_RAISE:
            sigaction(SIGSEGV, &engine_old, NULL);
            raise(SIGSEGV);
            return;
        case FAULT_SITE_ABORT:
            abort();
        case FAULT_SITE_RECOVER:
            ((ucontext_t *)raw)->uc_mcontext.pc += 4;
            return;
        default: {
            volatile unsigned char *bad = (volatile unsigned char *)0x2a;
            (void)*bad;
            return;
        }
    }
}

int fault_site_install(int ending) {
    engine_ending = ending;
    stack_t stack;
    memset(&stack, 0, sizeof stack);
    stack.ss_sp = engine_stack;
    stack.ss_size = sizeof engine_stack;
    if (sigaltstack(&stack, NULL) != 0) return -1;
    struct sigaction action;
    memset(&action, 0, sizeof action);
    action.sa_sigaction = engine_handler;
    action.sa_flags = SA_SIGINFO | SA_ONSTACK;
    sigemptyset(&action.sa_mask);
    return sigaction(SIGSEGV, &action, &engine_old);
}
