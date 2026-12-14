// fault-site-test: "null" and "x18" end with SIGSEGV at address 0x1087b in its own library, as an app whose table base
// is NULL does: byte 0x1087b through a NULL base (libfault-site.c) and through x18 = 0 (libfault-site-x18.S); on
// Android the shell answers 139. "exception" throws a C++ exception in one of its libraries and catches it in another
// (libfault-site-throw.cpp, libfault-site-catch.cpp), prints "caught" and ends with 0. The other modes make the same read
// through a NULL base with an app's own crash handler installed first (libfault-site.h), which ends as its mode says:
// "chained" restores the old action and returns (139), "abort" calls abort() (134), "twice" sits under a reporter that a
// second library installs over it and that calls it, and restores the old action and raises SIGSEGV (139), "recover"
// moves past the load, after which the program prints "recovered" and calls abort() (134), "crash" faults itself (139).
// "gx18" sets the guest's x18 to a table's base and reads through a NULL base in another register (139): the fault-site
// line's x18 (the hardware's) and gx18 (the guest's) differ. "returned" reads a 64-bit field at +0x408 of a record
// whose address is a number lseek returned (0x10470): SIGSEGV at 0x10878 (139), and the line's base-from names lseek.
// "sized" does the same through fstat's st_size of a file of 0x10470 bytes: base-from names fstat's st_size.
// "message" writes a line to stderr, sets bionic's abort message and calls abort() (134), as an engine's
// std::terminate or a library's assert does: the runtime's abort-site line quotes both.
// "history" first has its library open /proc/self/maps, a /dev file that is not there, the library's own file
// (/data/local/tmp/lib-copy/libfault-site.so) and an APK (fault_site_touch_files), calls dlsym 100 times, then reads
// through a NULL base (139): the fault-history line after the fault-site line lists those calls (not the dlsym ones,
// the runtime's own) and counts what it did with the two files.
// runtime/tests/fault_site_run.py checks the runtime's fault-site line for each. Built with FAULT_SITE_MODE
// (fault-site-test-<mode>) it runs that mode without an argument, for runners that start a program without one
// (fixtures/tests.txt, the iPhone's fixture runner).
#include "libfault-site.h"

#include <android/set_abort_message.h>
#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

unsigned char fault_site_read(const unsigned char *base, unsigned long index);
unsigned char fault_site_read_x18(unsigned long index);
unsigned char fault_site_read_gx18(const unsigned char *base, unsigned long index);
double fault_site_read_returned(void);
double fault_site_read_sized(void);
int fault_site_touch_files(const char *own_file, const char *apk);
int fault_site_catch(void);

static const struct {
    const char *mode;
    int ending;  // the engine handler's, 0 for none
} modes[] = {
    {"null", 0},
    {"x18", 0},
    {"exception", 0},
    {"chained", FAULT_SITE_RETURN},
    {"abort", FAULT_SITE_ABORT},
    {"twice", FAULT_SITE_RAISE},
    {"recover", FAULT_SITE_RECOVER},
    {"crash", FAULT_SITE_CRASH},
    {"gx18", 0},
    {"returned", 0},
    {"sized", 0},
    {"message", 0},
    {"history", 0},
};

/// Loads the reporter's library, as an app loads a crash-reporting SDK, and installs its handler; 0 or -1.
static int install_reporter(void) {
    void *library = dlopen("libfault-site-reporter.so", RTLD_NOW);
    int (*install)(void) = library != NULL ? (int (*)(void))dlsym(library, "fault_site_install_reporter") : NULL;
    return install != NULL ? install() : -1;
}

int main(int argc, char **argv) {
    volatile unsigned long index = 0x1087b;  // not folded into the load
#ifdef FAULT_SITE_MODE
    const char *mode = argc == 1 ? FAULT_SITE_MODE : "";
    (void)argv;
#else
    const char *mode = argc == 2 ? argv[1] : "";
#endif
    int ending = -1;
    for (size_t at = 0; at < sizeof modes / sizeof modes[0]; ++at) {
        if (strcmp(mode, modes[at].mode) == 0) ending = modes[at].ending;
    }
    if (ending < 0) {
        fprintf(stderr, "usage: fault-site-test "
                        "null|x18|exception|chained|abort|twice|recover|crash|gx18|returned|sized|message|"
                        "history\n");
        return 2;
    }
    printf("reading %s\n", mode);
    fflush(stdout);
    if (strcmp(mode, "exception") == 0) {
        const int caught = fault_site_catch() == 0;
        printf("%s\n", caught ? "caught" : "not caught");
        return caught ? 0 : 1;
    }
    if (strcmp(mode, "x18") == 0) return fault_site_read_x18(index);
    if (strcmp(mode, "gx18") == 0) return fault_site_read_gx18((const unsigned char *)0, index);
    if (strcmp(mode, "returned") == 0 || strcmp(mode, "sized") == 0) {
        // Both read through their number and end with SIGSEGV; coming back means the file could not be set up (-1)
        // or the read did not fault.
        const double field = strcmp(mode, "returned") == 0 ? fault_site_read_returned() : fault_site_read_sized();
        printf("%s\n", field < 0.0 ? "setup failed" : "no fault");
        return 2;
    }
    if (strcmp(mode, "message") == 0) {
        fprintf(stderr, "fault-site-test: giving up in /data/local/tmp/fault-site-state\n");
        android_set_abort_message("fault-site-test: \"state\" broken at /data/local/tmp/fault-site-state");
        abort();
    }
    if (strcmp(mode, "history") == 0) {
        const int failed = fault_site_touch_files("/data/local/tmp/lib-copy/libfault-site.so",
                                                  "/data/local/tmp/fault-site-app.apk");
        if (failed != 0) {
            printf("touch failed at %d\n", failed);
            return 2;
        }
        // Then resolves a function 100 times, as an engine's main thread does by the thousand: dlsym is one of the
        // runtime's own syscalls, which the history leaves out, so the calls above stay the newest ones it shows.
        for (int index = 0; index < 100; ++index) {
            if (dlsym(RTLD_DEFAULT, "getppid") == NULL) {
                printf("no getppid: %s\n", dlerror());
                return 2;
            }
        }
    }
    if (ending != 0 && fault_site_install(ending) != 0) {
        printf("no handler\n");
        return 1;
    }
    if (strcmp(mode, "twice") == 0 && install_reporter() != 0) {
        printf("no reporter: %s\n", dlerror());
        return 1;
    }
    const unsigned char value = fault_site_read((const unsigned char *)0, index);
    if (strcmp(mode, "recover") != 0) return value;
    printf("recovered\n");
    fflush(stdout);
    abort();
}
