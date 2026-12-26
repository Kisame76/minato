// syscall-answers-test: what libc's calls answer whose system calls a kernel without them would refuse: resource use
// (getrusage, times), file locks (flock), residency and locking of memory (mincore, mlock and the RLIMIT_MEMLOCK they
// count against), interval timers (setitimer, getitimer), POSIX timers (timer_create and the rest, with a signal, a
// thread and no notification), waiting for children that do not exist (wait4, waitid), setting the own ids
// (setresuid) and extended attributes in the user namespace. Everything printed holds on any arm64 device: no time,
// size or id is printed, only whether it is in the range it must be in.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <semaphore.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <sys/times.h>
#include <sys/wait.h>
#include <sys/xattr.h>
#include <time.h>
#include <unistd.h>

static const char *name_of(int error) {
    switch (error) {
        case 0: return "ok";
        case EPERM: return "EPERM";
        case EBADF: return "EBADF";
        case ECHILD: return "ECHILD";
        case EAGAIN: return "EAGAIN";
        case ENOMEM: return "ENOMEM";
        case EFAULT: return "EFAULT";
        case EEXIST: return "EEXIST";
        case EINVAL: return "EINVAL";
        case ERANGE: return "ERANGE";
        case ENOSYS: return "ENOSYS";
        case ENODATA: return "ENODATA";
        case EOPNOTSUPP: return "EOPNOTSUPP";
        default: return "another error";
    }
}

/// The call's answer: "ok", or the name of its errno.
static const char *answer(long result) { return result == -1 ? name_of(errno) : "ok"; }

static const char *yes(int condition) { return condition ? "yes" : "no"; }

static double now(clockid_t clock) {
    struct timespec t;
    clock_gettime(clock, &t);
    return (double)t.tv_sec + (double)t.tv_nsec / 1e9;
}

/// Burns CPU on the calling thread for `seconds` of its own CPU time, or until `stop` says so.
static void spin(double seconds, int (*stop)(void)) {
    const double start = now(CLOCK_THREAD_CPUTIME_ID);
    volatile unsigned long sink = 0;
    while (now(CLOCK_THREAD_CPUTIME_ID) - start < seconds && (stop == NULL || !stop())) {
        for (int index = 0; index < 10000; ++index) sink += (unsigned long)index;
    }
}

static int pending_signal;
static int is_pending(void) {
    sigset_t set;
    sigpending(&set);
    return sigismember(&set, pending_signal);
}

/// Waits up to two seconds for `signal`, which the caller blocks; its siginfo in `info`.
static int take(int signal, siginfo_t *info) {
    sigset_t set;
    sigemptyset(&set);
    sigaddset(&set, signal);
    const struct timespec limit = {2, 0};
    return sigtimedwait(&set, info, &limit) == signal;
}

static void block(int signal) {
    sigset_t set;
    sigemptyset(&set);
    sigaddset(&set, signal);
    sigprocmask(SIG_BLOCK, &set, NULL);
}

static void resource_use(void) {
    struct rusage before, after, thread, children;
    errno = 0;
    printf("getrusage self: %s\n", answer(getrusage(RUSAGE_SELF, &before)));
    spin(0.1, NULL);
    getrusage(RUSAGE_SELF, &after);
    const double user_before = (double)before.ru_utime.tv_sec + (double)before.ru_utime.tv_usec / 1e6;
    const double user_after = (double)after.ru_utime.tv_sec + (double)after.ru_utime.tv_usec / 1e6;
    printf("getrusage self: user time grew with 0.1 s of CPU: %s\n", yes(user_after - user_before >= 0.05));
    printf("getrusage self: microseconds below a second: %s\n", yes(after.ru_utime.tv_usec < 1000000 &&
                                                                    after.ru_stime.tv_usec < 1000000));
    // ru_maxrss is in KiB: a small program has more than 100 KiB and less than 2 GiB.
    printf("getrusage self: max rss in KiB: %s\n", yes(after.ru_maxrss > 100 && after.ru_maxrss < 2 * 1024 * 1024));
    printf("getrusage thread: %s\n", answer(getrusage(RUSAGE_THREAD, &thread)));
    printf("getrusage thread: user time at least 0.05 s: %s\n",
           yes((double)thread.ru_utime.tv_sec + (double)thread.ru_utime.tv_usec / 1e6 >= 0.05));
    printf("getrusage children: %s\n", answer(getrusage(RUSAGE_CHILDREN, &children)));
    // No more: a program the shell started inherits what the shell's children used (Linux's signal_struct).
    printf("getrusage of 5: %s\n", answer(syscall(SYS_getrusage, 5, &children)));
    struct tms first, second;
    errno = 0;
    const clock_t start = times(&first);
    printf("times: %s\n", start == (clock_t)-1 ? name_of(errno) : "ok");
    spin(0.1, NULL);
    const struct timespec pause = {0, 50 * 1000 * 1000};
    nanosleep(&pause, NULL);
    const clock_t end = times(&second);
    printf("times: elapsed ticks grew: %s\n", yes(end > start));
    printf("times: user ticks grew: %s\n", yes(second.tms_utime > first.tms_utime));
    printf("times: children's ticks zero: %s\n", yes(second.tms_cutime == 0 && second.tms_cstime == 0));
}

static void file_locks(void) {
    const int first = open("syscall-answers-lock", O_CREAT | O_RDWR | O_TRUNC, 0600);
    const int second = open("syscall-answers-lock", O_RDWR);
    printf("flock exclusive: %s\n", answer(flock(first, LOCK_EX | LOCK_NB)));
    printf("flock exclusive again, own descriptor: %s\n", answer(flock(first, LOCK_EX | LOCK_NB)));
    printf("flock exclusive, second open: %s\n", answer(flock(second, LOCK_EX | LOCK_NB)));
    printf("flock shared, second open: %s\n", answer(flock(second, LOCK_SH | LOCK_NB)));
    printf("flock unlock: %s\n", answer(flock(first, LOCK_UN)));
    printf("flock exclusive, second open after unlock: %s\n", answer(flock(second, LOCK_EX | LOCK_NB)));
    printf("flock shared, first open: %s\n", answer(flock(first, LOCK_SH | LOCK_NB)));
    printf("flock without an operation: %s\n", answer(flock(first, 0)));
    printf("flock of a closed descriptor: %s\n", answer(flock(1000, LOCK_SH)));
    close(first);
    close(second);
    unlink("syscall-answers-lock");
}

static void memory(void) {
    const long page = getpagesize();
    char *pages = mmap(NULL, 4 * (size_t)page, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    pages[0] = 1;
    unsigned char vector[2] = {0xff, 0xff};
    printf("mincore: %s\n", answer(mincore(pages, 2 * (size_t)page, vector)));
    printf("mincore: the written page resident, the other not: %s\n", yes(vector[0] == 1 && vector[1] == 0));
    printf("mincore not on a page: %s\n", answer(mincore(pages + 1, (size_t)page, vector)));
    munmap(pages + 2 * page, 2 * (size_t)page);
    printf("mincore of unmapped pages: %s\n", answer(mincore(pages + 2 * page, (size_t)page, vector)));
    struct rlimit limit;
    printf("RLIMIT_MEMLOCK: %s\n", answer(getrlimit(RLIMIT_MEMLOCK, &limit)));
    printf("RLIMIT_MEMLOCK: soft 64 KiB to 8 MiB: %s\n",
           yes(limit.rlim_cur >= 64 * 1024 && limit.rlim_cur <= 8 * 1024 * 1024));
    printf("RLIMIT_MEMLOCK: soft %lu KiB, hard %lu KiB\n", (unsigned long)(limit.rlim_cur / 1024),
           (unsigned long)(limit.rlim_max / 1024));
    printf("mlock: %s\n", answer(mlock(pages, (size_t)page)));
    printf("munlock: %s\n", answer(munlock(pages, (size_t)page)));
    printf("mlock of unmapped pages: %s\n", answer(mlock(pages + 2 * page, (size_t)page)));
    printf("mlock2: %s\n", answer(syscall(SYS_mlock2, pages, page, 0)));
    printf("mlock2 with an unknown flag: %s\n", answer(syscall(SYS_mlock2, pages, page, 2)));
    munlock(pages, (size_t)page);
    printf("mlockall without flags: %s\n", answer(mlockall(0)));
    printf("mlockall current: %s\n", answer(mlockall(MCL_CURRENT)));
    printf("munlockall: %s\n", answer(munlockall()));
    munmap(pages, 2 * (size_t)page);
}

static void interval_timers(void) {
    struct itimerval value, old;
    printf("getitimer real, unset: %s\n", answer(getitimer(ITIMER_REAL, &value)));
    printf("getitimer real, unset: zero: %s\n", yes(value.it_value.tv_sec == 0 && value.it_value.tv_usec == 0 &&
                                                    value.it_interval.tv_sec == 0 && value.it_interval.tv_usec == 0));
    printf("getitimer of 5: %s\n", answer(getitimer(5, &value)));
    block(SIGALRM);
    const struct itimerval once = {{0, 0}, {0, 300000}};
    printf("setitimer real 0.3 s: %s\n", answer(setitimer(ITIMER_REAL, &once, NULL)));
    getitimer(ITIMER_REAL, &value);
    printf("getitimer real: left within 0.3 s: %s\n",
           yes(value.it_value.tv_sec == 0 && value.it_value.tv_usec > 0 && value.it_value.tv_usec <= 300000));
    siginfo_t info;
    printf("setitimer real: SIGALRM: %s\n", yes(take(SIGALRM, &info)));
    printf("setitimer real: si_code SI_KERNEL: %s\n", yes(info.si_code == SI_KERNEL));
    const struct itimerval periodic = {{0, 20000}, {0, 20000}};
    setitimer(ITIMER_REAL, &periodic, NULL);
    const int three = take(SIGALRM, &info) && take(SIGALRM, &info) && take(SIGALRM, &info);
    printf("setitimer real every 20 ms: three SIGALRMs: %s\n", yes(three));
    const struct itimerval off = {{0, 0}, {0, 0}};
    printf("setitimer real off: %s\n", answer(setitimer(ITIMER_REAL, &off, &old)));
    printf("setitimer real off: the old interval 20 ms: %s\n",
           yes(old.it_interval.tv_sec == 0 && old.it_interval.tv_usec == 20000));
    printf("setitimer of 5: %s\n", answer(setitimer(5, &once, NULL)));
    const struct itimerval bad = {{0, 0}, {0, 1000000}};
    printf("setitimer with a million microseconds: %s\n", answer(setitimer(ITIMER_REAL, &bad, NULL)));
    const int cpu[2] = {ITIMER_VIRTUAL, ITIMER_PROF};
    const int signals[2] = {SIGVTALRM, SIGPROF};
    const char *names[2] = {"virtual", "prof"};
    for (int index = 0; index < 2; ++index) {
        block(signals[index]);
        const struct itimerval cpu_once = {{0, 0}, {0, 50000}};
        printf("setitimer %s 0.05 s of CPU: %s\n", names[index], answer(setitimer(cpu[index], &cpu_once, NULL)));
        pending_signal = signals[index];
        spin(2.0, is_pending);
        printf("setitimer %s: its signal after CPU time: %s\n", names[index], yes(take(signals[index], &info)));
    }
}

static sem_t fired;
static int fired_value;
static pid_t fired_thread;

static void on_timer(union sigval value) {
    fired_value = value.sival_int;
    fired_thread = gettid();
    sem_post(&fired);
}

static void posix_timers(void) {
    timer_t timer;
    struct sigevent event;
    memset(&event, 0, sizeof event);
    event.sigev_notify = SIGEV_SIGNAL;
    event.sigev_signo = SIGUSR2;
    event.sigev_value.sival_int = 42;
    block(SIGUSR2);
    printf("timer_create monotonic, a signal: %s\n", answer(timer_create(CLOCK_MONOTONIC, &event, &timer)));
    struct itimerspec in = {{0, 0}, {0, 50 * 1000 * 1000}}, left;
    printf("timer_settime 0.05 s: %s\n", answer(timer_settime(timer, 0, &in, NULL)));
    printf("timer_gettime: %s\n", answer(timer_gettime(timer, &left)));
    printf("timer_gettime: left within 0.05 s: %s\n",
           yes(left.it_value.tv_sec == 0 && left.it_value.tv_nsec > 0 && left.it_value.tv_nsec <= 50 * 1000 * 1000));
    siginfo_t info;
    printf("timer: SIGUSR2: %s\n", yes(take(SIGUSR2, &info)));
    printf("timer: si_code SI_TIMER, the value 42: %s\n",
           yes(info.si_code == SI_TIMER && info.si_value.sival_int == 42));
    printf("timer_getoverrun: %d\n", timer_getoverrun(timer));
    // Every 5 ms while the signal is blocked for 0.1 s: one signal, and the expirations after it as its overrun.
    const struct itimerspec every = {{0, 5 * 1000 * 1000}, {0, 5 * 1000 * 1000}};
    timer_settime(timer, 0, &every, NULL);
    const struct timespec pause = {0, 100 * 1000 * 1000};
    nanosleep(&pause, NULL);
    const int taken = take(SIGUSR2, &info);
    const int overrun = timer_getoverrun(timer);
    printf("timer every 5 ms, blocked for 0.1 s: one signal, overruns counted: %s\n", yes(taken && overrun > 2));
    printf("timer: si_overrun the same: %s\n", yes(info.si_overrun == overrun));
    const struct itimerspec off = {{0, 0}, {0, 0}};
    struct itimerspec old;
    printf("timer_settime off: %s\n", answer(timer_settime(timer, 0, &off, &old)));
    printf("timer_settime off: the old interval 5 ms: %s\n",
           yes(old.it_interval.tv_sec == 0 && old.it_interval.tv_nsec == 5 * 1000 * 1000));
    const struct itimerspec bad = {{0, 0}, {0, 1000 * 1000 * 1000}};
    printf("timer_settime with a billion nanoseconds: %s\n", answer(timer_settime(timer, 0, &bad, NULL)));
    struct itimerspec absolute = {{0, 0}, {0, 0}};
    clock_gettime(CLOCK_MONOTONIC, &absolute.it_value);
    absolute.it_value.tv_nsec += 30 * 1000 * 1000;
    if (absolute.it_value.tv_nsec >= 1000 * 1000 * 1000) {
        absolute.it_value.tv_nsec -= 1000 * 1000 * 1000;
        absolute.it_value.tv_sec += 1;
    }
    printf("timer_settime absolute: %s\n", answer(timer_settime(timer, TIMER_ABSTIME, &absolute, NULL)));
    printf("timer absolute: SIGUSR2: %s\n", yes(take(SIGUSR2, &info)));
    printf("timer_delete: %s\n", answer(timer_delete(timer)));
    printf("timer_create of clock 99: %s\n", answer(timer_create(99, &event, &timer)));

    timer_t cpu_timer;
    printf("timer_create process CPU time: %s\n", answer(timer_create(CLOCK_PROCESS_CPUTIME_ID, &event, &cpu_timer)));
    const struct itimerspec cpu_once = {{0, 0}, {0, 50 * 1000 * 1000}};
    timer_settime(cpu_timer, 0, &cpu_once, NULL);
    pending_signal = SIGUSR2;
    spin(2.0, is_pending);
    printf("timer process CPU time: SIGUSR2 after CPU time: %s\n", yes(take(SIGUSR2, &info)));
    timer_delete(cpu_timer);

    timer_t quiet;
    struct sigevent none;
    memset(&none, 0, sizeof none);
    none.sigev_notify = SIGEV_NONE;
    printf("timer_create without notification: %s\n", answer(timer_create(CLOCK_MONOTONIC, &none, &quiet)));
    const struct itimerspec second = {{0, 0}, {1, 0}};
    timer_settime(quiet, 0, &second, NULL);
    timer_gettime(quiet, &left);
    printf("timer without notification: left within a second: %s\n",
           yes((left.it_value.tv_sec == 0 && left.it_value.tv_nsec > 0) ||
               (left.it_value.tv_sec == 1 && left.it_value.tv_nsec == 0)));
    timer_delete(quiet);

    timer_t threaded;
    struct sigevent thread_event;
    memset(&thread_event, 0, sizeof thread_event);
    thread_event.sigev_notify = SIGEV_THREAD;
    thread_event.sigev_notify_function = on_timer;
    thread_event.sigev_value.sival_int = 7;
    sem_init(&fired, 0, 0);
    printf("timer_create with a thread: %s\n", answer(timer_create(CLOCK_MONOTONIC, &thread_event, &threaded)));
    const struct itimerspec soon = {{0, 0}, {0, 20 * 1000 * 1000}};
    timer_settime(threaded, 0, &soon, NULL);
    struct timespec until;
    clock_gettime(CLOCK_REALTIME, &until);
    until.tv_sec += 2;
    const int called = sem_timedwait(&fired, &until) == 0;
    printf("timer with a thread: called with 7 on another thread: %s\n",
           yes(called && fired_value == 7 && fired_thread != gettid()));
    printf("timer_delete with a thread: %s\n", answer(timer_delete(threaded)));
}

static void children_and_ids(void) {
    int status;
    printf("wait4 any child: %s\n", answer(wait4(-1, &status, WNOHANG, NULL)));
    printf("waitpid any child, blocking: %s\n", answer(waitpid(-1, &status, 0)));
    siginfo_t info;
    printf("waitid all: %s\n", answer(waitid(P_ALL, 0, &info, WEXITED | WNOHANG)));
    printf("waitid without an event: %s\n", answer(waitid(P_ALL, 0, &info, WNOHANG)));
    printf("wait4 with an unknown option: %s\n", answer(wait4(-1, &status, 0x10000000, NULL)));
    const uid_t uid = getuid();
    printf("setresuid to the own uid: %s\n", answer(setresuid(uid, uid, uid)));
    printf("setresuid unchanged: %s\n", answer(setresuid((uid_t)-1, (uid_t)-1, (uid_t)-1)));
    printf("setresuid to root: %s\n", answer(setresuid(0, 0, 0)));
}

static void attributes(void) {
    const char *file = "syscall-answers-xattr";
    close(open(file, O_CREAT | O_RDWR | O_TRUNC, 0600));
    unlink("syscall-answers-link");
    symlink(file, "syscall-answers-link");
    printf("setxattr user: %s\n", answer(setxattr(file, "user.minato", "harbor", 6, 0)));
    char value[16] = {0};
    printf("getxattr user: %s\n", answer(getxattr(file, "user.minato", value, sizeof value)));
    printf("getxattr user: the value: %s\n", value);
    printf("getxattr user, size only: %ld\n", (long)getxattr(file, "user.minato", NULL, 0));
    printf("getxattr user, small buffer: %s\n", answer(getxattr(file, "user.minato", value, 2)));
    printf("getxattr missing: %s\n", answer(getxattr(file, "user.other", value, sizeof value)));
    printf("setxattr create, exists: %s\n", answer(setxattr(file, "user.minato", "x", 1, XATTR_CREATE)));
    printf("setxattr replace, missing: %s\n", answer(setxattr(file, "user.other", "x", 1, XATTR_REPLACE)));
    printf("setxattr without a namespace: %s\n", answer(setxattr(file, "minato", "x", 1, 0)));
    printf("getxattr without a namespace: %s\n", answer(getxattr(file, "minato", value, sizeof value)));
    char list[256];
    const ssize_t length = listxattr(file, list, sizeof list);
    int user = 0, others = 0;
    for (ssize_t at = 0; at < length; at += (ssize_t)strlen(list + at) + 1) {
        if (strcmp(list + at, "user.minato") == 0) {
            user = 1;
        } else if (strncmp(list + at, "user.", 5) == 0) {
            others = 1;
        }
    }
    printf("listxattr: user.minato listed, no other user name: %s\n", yes(user && !others));
    printf("listxattr, size only, at least the name: %s\n", yes(listxattr(file, NULL, 0) >= 12));
    printf("listxattr, small buffer: %s\n", answer(listxattr(file, list, 3)));
    const int descriptor = open(file, O_RDONLY);
    printf("fgetxattr user: %s\n", answer(fgetxattr(descriptor, "user.minato", value, sizeof value)));
    printf("fsetxattr user: %s\n", answer(fsetxattr(descriptor, "user.second", "2", 1, 0)));
    printf("flistxattr: user.second listed: %s\n",
           yes(flistxattr(descriptor, list, sizeof list) > 0 && memmem(list, sizeof list, "user.second", 12) != NULL));
    printf("fremovexattr user: %s\n", answer(fremovexattr(descriptor, "user.second")));
    close(descriptor);
    printf("lsetxattr user on a symbolic link: %s\n",
           answer(lsetxattr("syscall-answers-link", "user.minato", "x", 1, 0)));
    printf("lgetxattr user through a link, not followed: %s\n",
           answer(lgetxattr("syscall-answers-link", "user.minato", value, sizeof value)));
    printf("getxattr user through a link, followed: %s\n",
           answer(getxattr("syscall-answers-link", "user.minato", value, sizeof value)));
    printf("removexattr user: %s\n", answer(removexattr(file, "user.minato")));
    printf("removexattr missing: %s\n", answer(removexattr(file, "user.minato")));
    printf("lremovexattr user on a symbolic link: %s\n",
           answer(lremovexattr("syscall-answers-link", "user.minato")));
    unlink("syscall-answers-link");
    unlink(file);
}

int main(void) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    resource_use();
    file_locks();
    memory();
    interval_timers();
    posix_timers();
    children_and_ids();
    attributes();
    printf("done\n");
    return 0;
}
