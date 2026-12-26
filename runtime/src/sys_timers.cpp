// Interval timers (getitimer, setitimer) and POSIX timers (timer_create and its relatives) as Linux 6.6 runs them
// (kernel/time/itimer.c, posix-timers.c, posix-cpu-timers.c), on one host thread of the runtime's: it sleeps until
// the next expiry and puts each timer's signal into the guest's queues (signals::send_to_process,
// send_timer_signal), so that a timer's signal reaches the guest's handlers only, never a host one. A CPU-time clock
// has no host timer to wait on: while one is armed, the thread reads the CPU time every 2 ms; a CPU interval timer
// fires at most once a tick, as Linux checks them on its ticks.
//
// A POSIX timer's signal is an entry of its own in the queue (Linux's preallocated sigqueue): while it waits, a
// further expiry counts on it (si_overrun) and sends nothing. A periodic timer is set again when its signal is taken
// (posixtimer_rearm; ITIMER_REAL at any SIGALRM's), not when it fires: the periods that passed meanwhile are its
// overrun, which timer_getoverrun and si_overrun give. One whose signal is ignored goes on from where it fired, one
// tick on at least. With the program's end every timer stops, and no signal is sent once the host's exit() runs the
// static destructors.

#include "process_exit.h"
#include "signals.h"
#include "signals_blocked.h"
#include "syscalls.h"

#include <mach/mach.h>
#include <pthread.h>
#include <sched.h>
#include <sys/resource.h>
#include <time.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <map>
#include <mutex>
#include <vector>

namespace apkrt::sys {
namespace {

using signals::LinuxSiginfo;

constexpr std::int64_t second = 1'000'000'000;
constexpr std::int64_t tick = 4'000'000;  // TICK_NSEC of Android's kernels (GKI's HZ 250)
constexpr std::int64_t cpu_poll = 2'000'000;
constexpr std::int64_t forever = std::numeric_limits<std::int64_t>::max();
constexpr int sigalrm = 14, sigvtalrm = 26, sigprof = 27, signal_max = 64;
constexpr std::int32_t si_timer = -2, si_kernel = 0x80;
constexpr int sigev_signal = 0, sigev_none = 1, sigev_thread = 2, sigev_thread_id = 4;
constexpr int itimer_real = 0, itimer_virtual = 1, itimer_prof = 2;

/// What a timer's time is: a host clock, the process's CPU time (user and system, or user alone for
/// ITIMER_VIRTUAL), or one thread's.
enum class Clock { host, process_cpu, user_cpu, thread_cpu };

struct Timer {
    Clock clock = Clock::host;
    clockid_t host_clock = CLOCK_UPTIME_RAW;  // its clock_id's
    clockid_t run_clock = CLOCK_UPTIME_RAW;   // what it runs on: a relative CLOCK_REALTIME one on CLOCK_MONOTONIC's
    thread_act_t thread = MACH_PORT_NULL;     // thread_cpu: a send right of the timer's own
    int notify = sigev_signal;
    int signal = 0;
    std::int32_t tid = 0;      // sigev_thread_id: the thread its signal goes to
    std::uint64_t value = 0;   // si_value
    std::int64_t expiry = 0;   // on its clock, in nanoseconds
    std::int64_t interval = 0;
    bool armed = false;
    bool queued = false;         // ITIMER_REAL: its SIGALRM waits to be taken
    bool in_queue = false;       // a POSIX timer's entry waits in a queue (the sigqueue is on a list)
    bool rearm_pending = false;  // a periodic POSIX timer waits for its signal to be taken (REQUEUE_PENDING)
    bool retry = false;          // a one-shot whose signal met a full queue: sent again a tick later
    std::uint32_t generation = 0;     // counts timer_settime's, so that a late look at a send leaves a new setting
    std::int64_t fired_at = -1;       // a CPU interval timer's last expiry, on CLOCK_UPTIME_RAW; -1: none yet
    std::int64_t overrun = -1;        // it_overrun
    std::int64_t overrun_last = 0;    // it_overrun_last, what timer_getoverrun gives
    std::int64_t queued_overrun = 0;  // expiries while its entry waited (send_sigqueue's si_overrun++)
};

/// The timers' state, under timers_lock: a spin lock, as signals' take calls in on the way to a guest handler. It is
/// held only for a look at the clocks and never around another lock; no signal is sent with it held. The map lives
/// on past the process's static destructors, which an exit() runs while the timer thread may look at it.
std::atomic_flag timers_lock = ATOMIC_FLAG_INIT;
std::map<std::int32_t, Timer> &posix_timers = *new std::map<std::int32_t, Timer>;
Timer interval_timers[3];
std::int32_t next_id = 0;
std::atomic<bool> any_armed{false};  // a timer was armed once: signals' take has work to do here

class TimersLock {
public:
    TimersLock() {
        while (timers_lock.test_and_set(std::memory_order_acquire)) {
        }
    }
    ~TimersLock() { timers_lock.clear(std::memory_order_release); }
    TimersLock(const TimersLock &) = delete;
    TimersLock &operator=(const TimersLock &) = delete;
};

/// The timer thread's wake-up: a Mach semaphore, which a guest thread may signal on its way to a handler too.
semaphore_t wake = MACH_PORT_NULL;
std::once_flag started;
// The host's exit(): the timer thread sends no more, and exit() waits for a send under way, whose registry of
// threads its destructors free.
std::atomic<bool> exiting{false};
std::atomic<bool> sending{false};

void at_exit() {
    exiting.store(true);
    while (sending.load()) sched_yield();
}

/// ktime_add_safe: a sum past the clock's end stays at its end.
std::int64_t add_saturated(std::int64_t a, std::int64_t b) {
    std::int64_t sum;
    return __builtin_add_overflow(a, b, &sum) ? forever : sum;
}

std::int64_t uptime() {
    return static_cast<std::int64_t>(clock_gettime_nsec_np(CLOCK_UPTIME_RAW));
}

std::int64_t now_of(const Timer &timer) {
    switch (timer.clock) {
        case Clock::host: return static_cast<std::int64_t>(clock_gettime_nsec_np(timer.run_clock));
        case Clock::process_cpu: return static_cast<std::int64_t>(clock_gettime_nsec_np(CLOCK_PROCESS_CPUTIME_ID));
        case Clock::user_cpu: {
            rusage usage{};
            ::getrusage(RUSAGE_SELF, &usage);
            return static_cast<std::int64_t>(usage.ru_utime.tv_sec) * second + usage.ru_utime.tv_usec * 1000;
        }
        case Clock::thread_cpu: {
            thread_basic_info_data_t info{};
            mach_msg_type_number_t count = THREAD_BASIC_INFO_COUNT;
            if (thread_info(timer.thread, THREAD_BASIC_INFO, reinterpret_cast<thread_info_t>(&info), &count) !=
                KERN_SUCCESS) {
                return -1;  // the thread is gone: its clock stands still
            }
            return (static_cast<std::int64_t>(info.user_time.seconds) + info.system_time.seconds) * second +
                   (static_cast<std::int64_t>(info.user_time.microseconds) + info.system_time.microseconds) * 1000;
        }
    }
    return 0;
}

/// hrtimer_forward: moves a passed expiry on by whole intervals until it lies after `now`; how many.
std::int64_t forward_expiry(Timer &timer, std::int64_t now) {
    if (timer.interval <= 0 || now < timer.expiry) return 0;
    const std::int64_t periods = (now - timer.expiry) / timer.interval + 1;
    std::int64_t step;
    const bool past_end = __builtin_mul_overflow(periods, timer.interval, &step);
    timer.expiry = past_end ? forever : add_saturated(timer.expiry, step);
    return periods;
}

std::int32_t as_overrun(std::int64_t overrun) {
    return static_cast<std::int32_t>(std::clamp<std::int64_t>(overrun, 0, std::numeric_limits<std::int32_t>::max()));
}

struct Send {
    std::int32_t id;   // the POSIX timer's, or -1 - which for an interval timer
    std::int32_t tid;  // 0: to the process
    int signal;
    LinuxSiginfo info;
    std::uint32_t generation;
};

/// One look at every timer, with timers_lock held: those whose time came go into `sends`, and the answer is how long
/// the thread may sleep until the next one; -1 while none is armed.
std::int64_t expire(std::vector<Send> &sends) {
    std::int64_t sleep = -1;
    const auto wait = [&](std::int64_t left) { sleep = sleep < 0 ? left : std::min(sleep, left); };
    const auto until = [&](const Timer &timer, std::int64_t now) {
        std::int64_t left = timer.expiry - now;
        if (timer.clock != Clock::host) left = std::min(left, cpu_poll);
        // A REALTIME timer looks again each second, for a clock that was set meanwhile.
        if (timer.clock == Clock::host && timer.run_clock == CLOCK_REALTIME) left = std::min(left, second);
        wait(left);
    };
    for (int which = 0; which < 3; ++which) {
        Timer &timer = interval_timers[which];
        if (!timer.armed || timer.queued) continue;
        const std::int64_t now = now_of(timer);
        if (now < timer.expiry) {
            until(timer, now);
            continue;
        }
        if (which != itimer_real) {  // check_cpu_itimer runs on a tick: once a tick at most
            const std::int64_t since = timer.fired_at < 0 ? tick : uptime() - timer.fired_at;
            if (since < tick) {
                wait(tick - since);
                continue;
            }
            timer.fired_at = uptime();
        }
        LinuxSiginfo info{};
        info.code = si_kernel;  // SEND_SIG_PRIV
        info.signo = which == itimer_real ? sigalrm : which == itimer_virtual ? sigvtalrm : sigprof;
        sends.push_back({-1 - which, 0, info.signo, info, timer.generation});
        if (timer.interval == 0) {
            timer.armed = false;
        } else if (which == itimer_real) {
            timer.queued = true;  // set again when a SIGALRM is taken
        } else {
            timer.expiry = add_saturated(timer.expiry, timer.interval);  // one interval on, at once
            wait(tick);
        }
    }
    for (auto &[id, timer] : posix_timers) {
        if (!timer.armed || timer.notify == sigev_none || timer.rearm_pending) continue;
        const std::int64_t now = now_of(timer);
        if (now < 0) continue;
        if (now < timer.expiry) {
            until(timer, now);
            continue;
        }
        if (timer.interval == 0) {
            timer.armed = false;
        } else {
            timer.rearm_pending = true;  // set again when its signal is taken
        }
        if (timer.in_queue) {  // its entry still waits: the expiry counts on it, nothing is sent
            ++timer.queued_overrun;
            continue;
        }
        timer.retry = false;
        LinuxSiginfo info{};
        info.signo = timer.signal;
        info.code = si_timer;
        const std::int32_t fields[2] = {id, 0};  // si_tid, si_overrun
        std::memcpy(info.fields.raw, fields, sizeof fields);
        std::memcpy(info.fields.raw + 8, &timer.value, sizeof timer.value);  // si_value
        timer.in_queue = true;
        timer.queued_overrun = 0;
        sends.push_back({id, timer.notify == sigev_thread_id ? timer.tid : 0, timer.signal, info, timer.generation});
    }
    return sleep < 0 ? -1 : std::max<std::int64_t>(sleep, 0);
}

/// With timers_lock held, for a timer whose signal queued nothing: a periodic one that waited for it to be taken goes
/// on from now, a tick on at least (posix_timer_fn's guard against a storm), the periods counted as overrun; a
/// one-shot sends its signal again a tick later.
void go_on(Timer &timer) {
    const std::int64_t now = now_of(timer);
    if (now < 0) return;
    if (timer.interval == 0) {
        timer.retry = true;
        timer.armed = true;
        timer.expiry = add_saturated(now, tick);
        return;
    }
    if (!timer.rearm_pending) return;
    timer.rearm_pending = false;
    timer.overrun += forward_expiry(timer, timer.interval < tick ? add_saturated(now, tick) : now);
}

/// After a POSIX timer's send that queued nothing (`result`: 1 ignored, else an error), with timers_lock held: its
/// entry is in no queue. Ignored, a periodic timer goes on and a one-shot ends; its own thread gone (ESRCH to `tid`)
/// stops it (posix_timer_event). A full queue, which a timer's own entry on Linux never meets, and the thread a
/// process-directed signal was meant for ending meanwhile do not: it goes on, the lost expiry counted in the next
/// signal's overrun.
void not_queued(std::int32_t id, std::uint32_t generation, std::int32_t tid, long result) {
    const auto found = posix_timers.find(id);
    if (found == posix_timers.end()) return;
    Timer &timer = found->second;
    timer.in_queue = false;
    if (timer.generation != generation) return;
    if (result == -3 && tid != 0) return;            // ESRCH
    if (result == 1 && timer.interval == 0) return;  // ignored
    go_on(timer);
}

/// With the program's end: every timer stops, as exit_itimers ends them.
void stop_all() {
    const TimersLock lock;
    for (Timer &timer : interval_timers) timer.armed = false;
    for (auto &[id, timer] : posix_timers) timer.armed = false;
}

void *timer_thread(void *) {
    std::vector<Send> sends;
    while (true) {
        if (process::ended() || exiting.load()) {
            stop_all();
            while (true) semaphore_wait(wake);
        }
        std::int64_t sleep;
        {
            const TimersLock lock;
            sends.clear();
            sleep = expire(sends);
        }
        bool again = false;
        for (const auto &send : sends) {
            sending.store(true);
            if (process::ended() || exiting.load()) {
                sending.store(false);
                break;
            }
            long result = 0;
            if (send.id < 0) {
                signals::send_to_process(send.signal, send.info);
            } else {
                result = signals::send_timer_signal(send.tid, send.signal, send.info, send.id);
            }
            sending.store(false);
            if (result == 0) continue;
            const TimersLock lock;
            not_queued(send.id, send.generation, send.tid, result);
            again = true;  // a timer went on: look again
        }
        if (again) continue;
        if (sleep < 0) {
            semaphore_wait(wake);
            continue;
        }
        const mach_timespec_t wait{static_cast<unsigned>(sleep / second), static_cast<clock_res_t>(sleep % second)};
        semaphore_timedwait(wake, wait);
    }
    return nullptr;
}

/// Starts the timer thread at the first timer armed, and wakes it to look again.
void wake_timers() {
    std::call_once(started, [] {
        semaphore_create(mach_task_self(), &wake, SYNC_POLICY_FIFO, 0);
        pthread_attr_t attributes;
        pthread_attr_init(&attributes);
        pthread_attr_setdetachstate(&attributes, PTHREAD_CREATE_DETACHED);
        const SignalsBlocked blocked;  // a runtime thread is born with every signal blocked
        pthread_t thread;
        pthread_create(&thread, &attributes, timer_thread, nullptr);
        pthread_attr_destroy(&attributes);
        std::atexit(at_exit);
        any_armed.store(true, std::memory_order_release);
    });
    semaphore_signal(wake);
}

/// struct timespec and struct timeval on Linux arm64: two 64-bit words each.
struct Pair {
    std::int64_t seconds, fraction;
};

bool valid_timespec(const Pair &time) {
    return time.seconds >= 0 && time.fraction >= 0 && time.fraction < second;
}

Pair to_timespec(std::int64_t nanoseconds) {
    return {nanoseconds / second, nanoseconds % second};
}

Pair to_timeval(std::int64_t nanoseconds) {
    return {nanoseconds / second, nanoseconds % second / 1000};
}

std::int64_t of_timespec(const Pair &time) {
    timespec host{static_cast<time_t>(time.seconds), static_cast<long>(time.fraction)};
    return nanoseconds_of(host);
}

/// The time left and the interval of a POSIX timer, as common_timer_get answers them.
void current(Timer &timer, Pair result[2]) {
    result[0] = to_timespec(timer.interval);
    result[1] = {0, 0};
    const bool none = timer.notify == sigev_none;
    if (!timer.armed || timer.retry) return;  // off, or a one-shot that fired
    const std::int64_t now = now_of(timer);
    if (timer.interval != 0 && (timer.rearm_pending || none)) timer.overrun += forward_expiry(timer, now);
    std::int64_t left;
    if (__builtin_sub_overflow(timer.expiry, now, &left)) left = forever;
    if (left > 0) result[1] = to_timespec(left);
    else if (!none) result[1] = {0, 1};
}

/// The time left and the interval of an interval timer (itimer_get_remtime, get_cpu_itimer).
void current_interval(int which, Pair result[2]) {
    const Timer &timer = interval_timers[which];
    result[0] = to_timeval(timer.interval);
    result[1] = {0, 0};
    if (!timer.armed || timer.queued) return;
    const std::int64_t left = timer.expiry - now_of(timer);
    if (which == itimer_real) result[1] = to_timeval(std::max<std::int64_t>(left, 1000));
    else result[1] = to_timeval(left > 0 ? left : tick);
}

}  // namespace

long sys_getitimer(int which, std::uint64_t value) {
    if (which < itimer_real || which > itimer_prof) return -linux_errno::einval;
    if (value == 0) return -linux_errno::efault;
    Pair result[2];
    {
        const TimersLock lock;
        current_interval(which, result);
    }
    std::memcpy(as_pointer<void>(value), result, sizeof result);
    return 0;
}

long sys_setitimer(int which, std::uint64_t value, std::uint64_t old_value) {
    Pair wanted[2] = {};  // it_interval, it_value; none given: off, as Linux takes it
    if (value != 0) std::memcpy(wanted, as_pointer<const void>(value), sizeof wanted);
    const auto valid = [](const Pair &time) {
        return time.seconds >= 0 && time.fraction >= 0 && time.fraction < 1'000'000;
    };
    if (!valid(wanted[0]) || !valid(wanted[1])) return -linux_errno::einval;
    if (which < itimer_real || which > itimer_prof) return -linux_errno::einval;
    const auto nanoseconds = [](const Pair &time) {
        timespec host{static_cast<time_t>(time.seconds), static_cast<long>(time.fraction * 1000)};
        return nanoseconds_of(host);
    };
    Pair old[2];
    bool armed;
    {
        const TimersLock lock;
        current_interval(which, old);
        Timer &timer = interval_timers[which];
        timer.clock = which == itimer_real      ? Clock::host
                      : which == itimer_virtual ? Clock::user_cpu
                                                : Clock::process_cpu;
        timer.host_clock = timer.run_clock = CLOCK_UPTIME_RAW;  // ITIMER_REAL runs on CLOCK_MONOTONIC
        timer.queued = false;
        timer.fired_at = -1;
        std::int64_t start = nanoseconds(wanted[1]);
        // do_setitimer forgets ITIMER_REAL's interval when it stops; set_cpu_itimer keeps a CPU timer's.
        timer.interval = start == 0 && which == itimer_real ? 0 : nanoseconds(wanted[0]);
        // set_cpu_itimer adds a tick to a CPU timer's first expiry.
        constexpr std::int64_t longest = std::numeric_limits<std::int64_t>::max() / 2;  // no overflow on any clock
        if (start != 0 && which != itimer_real) start = std::min(start, longest) + tick;
        timer.armed = start != 0;
        armed = timer.armed;
        if (armed) timer.expiry = now_of(timer) + std::min(start, longest);
    }
    if (armed) wake_timers();
    if (old_value != 0) std::memcpy(as_pointer<void>(old_value), old, sizeof old);
    return 0;
}

long sys_timer_create(int linux_clock, std::uint64_t event, std::uint64_t id_address) {
    Timer timer;
    bool alarm = false;
    switch (linux_clock) {
        case 2: timer.clock = Clock::process_cpu; break;
        case 3: timer.clock = Clock::thread_cpu; break;
        case 4:  // CLOCK_MONOTONIC_RAW and the coarse clocks have no timers
        case 5:
        case 6: return -linux_errno::eopnotsupp;
        case 8:  // the *_ALARM clocks need CAP_WAKE_ALARM (alarm_timer_create), checked last
        case 9: alarm = true; [[fallthrough]];
        default: {
            const auto host = darwin_clock(linux_clock);
            if (!host) return -linux_errno::einval;
            timer.host_clock = timer.run_clock = *host;
        }
    }
    if (event != 0) {  // struct sigevent: sigev_value, sigev_signo, sigev_notify, then the thread id
        std::int32_t words[3];
        std::memcpy(&timer.value, as_pointer<const void>(event), sizeof timer.value);
        std::memcpy(words, as_pointer<const char>(event) + 8, sizeof words);
        timer.signal = words[0];
        timer.notify = words[1];
        timer.tid = words[2];
        const bool signalled = timer.notify == sigev_signal || timer.notify == sigev_thread ||
                               timer.notify == sigev_thread_id;
        if (!signalled && timer.notify != sigev_none) return -linux_errno::einval;  // good_sigevent
        if (timer.notify == sigev_thread_id && signals::send_to_thread(timer.tid, 0, LinuxSiginfo{}) != 0) {
            return -linux_errno::einval;  // not a thread of the process
        }
        if (signalled && (timer.signal <= 0 || timer.signal > signal_max)) return -linux_errno::einval;
    } else {
        timer.signal = sigalrm;
    }
    if (id_address == 0) return -linux_errno::efault;
    if (alarm) return -linux_errno::eperm;
    std::int32_t id;
    {
        const TimersLock lock;
        do {
            id = next_id;
            next_id = next_id == std::numeric_limits<std::int32_t>::max() ? 0 : next_id + 1;
        } while (posix_timers.contains(id));
        if (event == 0) timer.value = static_cast<std::uint32_t>(id);  // sival_int: the timer's id
        if (timer.clock == Clock::thread_cpu) timer.thread = mach_thread_self();
        posix_timers[id] = timer;
    }
    *as_pointer<std::int32_t>(id_address) = id;
    return 0;
}

long sys_timer_settime(int id, int flags, std::uint64_t value, std::uint64_t old_value) {
    constexpr int timer_abstime = 1;
    if (value == 0) return -linux_errno::einval;
    Pair wanted[2];  // it_interval, it_value
    std::memcpy(wanted, as_pointer<const void>(value), sizeof wanted);
    if (!valid_timespec(wanted[0]) || !valid_timespec(wanted[1])) return -linux_errno::einval;
    Pair old[2];
    bool wake_up;
    {
        const TimersLock lock;
        const auto found = posix_timers.find(id);
        if (found == posix_timers.end()) return -linux_errno::einval;
        Timer &timer = found->second;
        current(timer, old);
        ++timer.generation;
        timer.interval = 0;
        timer.armed = false;
        timer.rearm_pending = false;
        timer.retry = false;
        timer.overrun_last = 0;
        const std::int64_t start = of_timespec(wanted[1]);
        if (start != 0) {
            const bool absolute = (flags & timer_abstime) != 0;
            // hrtimer_init runs a relative CLOCK_REALTIME timer on CLOCK_MONOTONIC.
            timer.run_clock = !absolute && timer.host_clock == CLOCK_REALTIME ? CLOCK_UPTIME_RAW : timer.host_clock;
            timer.interval = of_timespec(wanted[0]);
            constexpr std::int64_t longest = std::numeric_limits<std::int64_t>::max() / 2;
            timer.expiry = absolute ? start : now_of(timer) + std::min(start, longest);
            timer.armed = true;
        }
        wake_up = timer.armed && timer.notify != sigev_none;
    }
    if (wake_up) wake_timers();
    if (old_value != 0) std::memcpy(as_pointer<void>(old_value), old, sizeof old);
    return 0;
}

long sys_timer_gettime(int id, std::uint64_t value) {
    Pair result[2];
    {
        const TimersLock lock;
        const auto found = posix_timers.find(id);
        if (found == posix_timers.end()) return -linux_errno::einval;
        current(found->second, result);
    }
    if (value == 0) return -linux_errno::efault;
    std::memcpy(as_pointer<void>(value), result, sizeof result);
    return 0;
}

long sys_timer_getoverrun(int id) {
    const TimersLock lock;
    const auto found = posix_timers.find(id);
    if (found == posix_timers.end()) return -linux_errno::einval;
    return as_overrun(found->second.overrun_last);
}

/// A deleted timer's signal that waits stays queued, as Linux keeps it (sigqueue_free).
long sys_timer_delete(int id) {
    thread_act_t thread = MACH_PORT_NULL;
    {
        const TimersLock lock;
        const auto found = posix_timers.find(id);
        if (found == posix_timers.end()) return -linux_errno::einval;
        thread = found->second.thread;
        posix_timers.erase(found);
    }
    if (thread != MACH_PORT_NULL) mach_port_deallocate(mach_task_self(), thread);
    return 0;
}

}  // namespace apkrt::sys

namespace apkrt::signals {

/// dequeue_signal's part for timers: a POSIX timer's signal sets a periodic timer again and gives the periods that
/// passed meanwhile as si_overrun (posixtimer_rearm); a SIGALRM sets a periodic ITIMER_REAL again.
void timer_signal_taken(LinuxSiginfo &info, std::int32_t id) {
    using namespace apkrt::sys;
    if (!any_armed.load(std::memory_order_acquire)) return;
    if (info.signo == sigalrm) {
        bool again = false;
        {
            const TimersLock lock;
            Timer &timer = interval_timers[itimer_real];
            if (timer.armed && timer.queued) {
                timer.queued = false;
                forward_expiry(timer, now_of(timer));
                again = true;
            }
        }
        if (again) semaphore_signal(wake);
    }
    if (id < 0) return;
    std::int32_t fields[2];  // si_tid, si_overrun
    std::memcpy(fields, info.fields.raw, sizeof fields);
    bool again = false;
    {
        const TimersLock lock;
        const auto found = posix_timers.find(id);
        if (found == posix_timers.end()) return;
        Timer &timer = found->second;
        timer.in_queue = false;
        std::int64_t overrun = timer.queued_overrun;
        timer.queued_overrun = 0;
        if (timer.rearm_pending && timer.armed && timer.interval != 0) {
            timer.rearm_pending = false;
            timer.overrun += forward_expiry(timer, now_of(timer));
            timer.overrun_last = timer.overrun;
            timer.overrun = -1;
            overrun += timer.overrun_last;
            again = true;
        }
        fields[1] = as_overrun(overrun);
    }
    std::memcpy(info.fields.raw, fields, sizeof fields);
    if (again) semaphore_signal(wake);
}

/// The entry left untaken: the timer may queue its signal again. Flushed, a periodic one that waited for it to be
/// taken waits on, until timer_settime sets it again, as on Linux 6.6, where posixtimer_rearm never comes for it.
/// Lost, it goes on, and a one-shot that timer_settime did not set again meanwhile sends its signal again.
void timer_signal_dropped(std::int32_t id, bool flushed) {
    using namespace apkrt::sys;
    bool again = false;
    {
        const TimersLock lock;
        const auto found = posix_timers.find(id);
        if (found == posix_timers.end()) return;
        Timer &timer = found->second;
        timer.in_queue = false;
        timer.queued_overrun = 0;
        if (!flushed && (timer.interval != 0 || !timer.armed)) {
            go_on(timer);
            again = true;
        }
    }
    if (again && wake != MACH_PORT_NULL) semaphore_signal(wake);
}

}  // namespace apkrt::signals
