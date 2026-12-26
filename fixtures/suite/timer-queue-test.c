// A POSIX timer's signal is an entry of its own in the signal queue, as Linux queues a timer's preallocated
// sigqueue: beside a kill() of the same standard signal and another timer's, each is taken on its own; a kill()
// while a timer's waits is dropped as any standard signal already pending; after a flush by SIG_IGN the timer
// queues it again; a signal ignored by default but blocked waits for sigtimedwait; behind 64 queued real-time
// signals a one-shot timer's still comes. Then what timer_settime, timer_gettime and setitimer answer for a missing
// value, a timer that is gone and a CPU timer set to 0 with an interval.
#include <errno.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

static const char *code_name(int code) {
    switch (code) {
        case SI_USER: return "SI_USER";
        case SI_TIMER: return "SI_TIMER";
        case SI_QUEUE: return "SI_QUEUE";
        case SI_TKILL: return "SI_TKILL";
        default: return "another code";
    }
}

static void sleep_ms(long ms) {
    struct timespec time = {ms / 1000, ms % 1000 * 1000000};
    while (nanosleep(&time, &time) != 0 && errno == EINTR) {
    }
}

static timer_t make_timer(int signal, int value) {
    struct sigevent event;
    memset(&event, 0, sizeof event);
    event.sigev_notify = SIGEV_SIGNAL;
    event.sigev_signo = signal;
    event.sigev_value.sival_int = value;
    timer_t timer = 0;
    if (timer_create(CLOCK_MONOTONIC, &event, &timer) != 0) printf("timer_create: %s\n", strerror(errno));
    return timer;
}

static void arm(timer_t timer, long ms) {
    struct itimerspec value = {{0, 0}, {ms / 1000, ms % 1000 * 1000000}};
    if (timer_settime(timer, 0, &value, NULL) != 0) printf("timer_settime: %s\n", strerror(errno));
}

// Takes every pending `signal` without waiting, one line each.
static void take_all(const char *what, int signal) {
    sigset_t set;
    sigemptyset(&set);
    sigaddset(&set, signal);
    const struct timespec none = {0, 0};
    for (int i = 0; i < 8; ++i) {
        siginfo_t info;
        memset(&info, 0, sizeof info);
        if (sigtimedwait(&set, &info, &none) < 0) {
            printf("%s: then %s\n", what, errno == EAGAIN ? "EAGAIN" : strerror(errno));
            return;
        }
        if (info.si_code == SI_TIMER) {
            printf("%s: %s, value %d, overrun %d\n", what, code_name(info.si_code), info.si_value.sival_int,
                   info.si_overrun);
        } else {
            printf("%s: %s\n", what, code_name(info.si_code));
        }
    }
    printf("%s: more than 8\n", what);
}

int main(void) {
    sigset_t blocked;
    sigemptyset(&blocked);
    sigaddset(&blocked, SIGUSR1);
    sigaddset(&blocked, SIGUSR2);
    sigaddset(&blocked, SIGURG);
    sigprocmask(SIG_BLOCK, &blocked, NULL);

    // A kill() and two timers of SIGUSR1: three signals to take.
    kill(getpid(), SIGUSR1);
    timer_t first = make_timer(SIGUSR1, 1), second = make_timer(SIGUSR1, 2);
    arm(first, 10);
    arm(second, 20);
    sleep_ms(100);
    take_all("SIGUSR1 of a kill and two timers", SIGUSR1);

    // A timer's SIGUSR1 waits, then a kill() of it.
    timer_t late = make_timer(SIGUSR1, 6);
    arm(late, 10);
    sleep_ms(60);
    kill(getpid(), SIGUSR1);
    take_all("SIGUSR1 of a timer, then a kill", SIGUSR1);
    timer_delete(late);

    // A timer's waiting signal dropped by SIG_IGN, the timer set again.
    timer_t third = make_timer(SIGUSR2, 3);
    arm(third, 10);
    sleep_ms(60);
    signal(SIGUSR2, SIG_IGN);
    signal(SIGUSR2, SIG_DFL);
    take_all("SIGUSR2 after SIG_IGN", SIGUSR2);
    arm(third, 10);
    sleep_ms(60);
    take_all("SIGUSR2 of the timer set again", SIGUSR2);

    // SIGURG, which its default action ignores, blocked.
    timer_t fourth = make_timer(SIGURG, 4);
    arm(fourth, 10);
    sleep_ms(60);
    take_all("SIGURG blocked", SIGURG);

    // 64 queued real-time signals, then a one-shot timer's: taken after them, none lost.
    const int queued_signal = SIGRTMIN + 1, timer_signal = SIGRTMIN + 2;
    sigset_t both;
    sigemptyset(&both);
    sigaddset(&both, queued_signal);
    sigaddset(&both, timer_signal);
    sigprocmask(SIG_BLOCK, &both, NULL);
    union sigval nothing = {.sival_int = 0};
    int sent = 0, taken = 0;
    for (int i = 0; i < 64; ++i) sent += sigqueue(getpid(), queued_signal, nothing) == 0;
    timer_t fifth = make_timer(timer_signal, 5);
    arm(fifth, 10);
    sleep_ms(60);
    const struct timespec a_while = {0, 200000000};
    for (int i = 0; i < 70; ++i) {
        siginfo_t info;
        memset(&info, 0, sizeof info);
        if (sigtimedwait(&both, &info, &a_while) < 0) {
            const char *end = errno == EAGAIN ? "EAGAIN" : strerror(errno);
            printf("behind %d queued signals: %d taken, then %s\n", sent, taken, end);
            break;
        }
        if (info.si_code == SI_QUEUE && info.si_signo == queued_signal) {
            ++taken;
        } else {
            printf("behind %d queued signals: %d taken, then %s, value %d, overrun %d\n", sent, taken,
                   code_name(info.si_code), info.si_value.sival_int, info.si_overrun);
            taken = 0;
        }
    }
    timer_delete(fifth);

    const int id = (int)(intptr_t)first;
    errno = 0;
    long result = syscall(__NR_timer_settime, id, 0, NULL, NULL);
    printf("timer_settime without a value: %ld, %s\n", result, result < 0 ? strerror(errno) : "no error");
    timer_delete(first);
    errno = 0;
    result = syscall(__NR_timer_gettime, id, NULL);
    printf("timer_gettime of a deleted timer, no buffer: %ld, %s\n", result, result < 0 ? strerror(errno) : "no error");
    timer_delete(second);
    timer_delete(third);
    timer_delete(fourth);

    struct itimerval wanted = {{1, 0}, {0, 0}}, got;
    setitimer(ITIMER_PROF, &wanted, NULL);
    getitimer(ITIMER_PROF, &got);
    printf("ITIMER_PROF set to 0 with an interval of 1 s: interval %ld s %ld us, value %ld s %ld us\n",
           (long)got.it_interval.tv_sec, (long)got.it_interval.tv_usec, (long)got.it_value.tv_sec,
           (long)got.it_value.tv_usec);
    setitimer(ITIMER_REAL, &wanted, NULL);
    getitimer(ITIMER_REAL, &got);
    printf("ITIMER_REAL set to 0 with an interval of 1 s: interval %ld s %ld us, value %ld s %ld us\n",
           (long)got.it_interval.tv_sec, (long)got.it_interval.tv_usec, (long)got.it_value.tv_sec,
           (long)got.it_value.tv_usec);
    printf("done\n");
    return 0;
}
