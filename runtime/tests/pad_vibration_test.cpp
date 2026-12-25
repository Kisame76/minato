// Checks the pad vibration requests (a pad's InputDevice vibrator): APKRT_REQUEST_PAD_VIBRATE with a struct
// apkrt_pad_vibration is copied, checked and handed to the host's pad handler as it was, with the steps past its count
// zeroed; APKRT_REQUEST_PAD_VIBRATE_CANCEL reaches the handler as a pattern of no steps with its device and token. A
// bad device, step count, repeat or duration and an address that cannot be read are refused and reach no handler.
// The handler runs with the runtime signal blocked. A process has one session, so one begin, lazily, with a handler
// that records the calls; the test's thread plays the guest and calls the dispatcher directly, as session_test.cpp
// does.
#include "syscall_frame.h"

#include "APKRuntime/apkrt.h"
#include "check.h"

#include <signal.h>
#include <sys/mman.h>
#include <unistd.h>

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <utility>
#include <vector>

namespace {

constexpr long efault = 14, einval = 22;

// The record's fields keep their places; vibrators comes last.
static_assert(offsetof(apkrt_device_event, name) == 24 && offsetof(apkrt_device_event, vibrators) == 88 &&
              sizeof(apkrt_device_event) == 92);
static_assert(sizeof(apkrt_pad_vibration) == 1016 && offsetof(apkrt_pad_vibration, durations_ms) == 16);

template <typename T>
std::uint64_t address(T *pointer) {
    return reinterpret_cast<std::uint64_t>(pointer);
}

/// A syscall of the calling host thread, straight into the dispatcher, as session_test.cpp does.
long call(std::uint64_t number, std::uint64_t a0 = 0, std::uint64_t a1 = 0, std::uint64_t a2 = 0) {
    apkrt_syscall_frame frame{};
    frame.x[0] = a0;
    frame.x[1] = a1;
    frame.x[2] = a2;
    frame.x[8] = number;
    apkrt_syscall_dispatch(&frame);
    return static_cast<long>(frame.x[0]);
}

/// A call of the host's pad handler as it saw it.
struct Seen {
    apkrt_pad_vibration vibration;
    bool signal_blocked = false;
};

std::mutex seen_lock;
std::vector<Seen> seen;

/// Whether the calling thread blocks SIGURG, the runtime signal, as the host's handlers must run.
bool runtime_signal_blocked() {
    sigset_t blocked;
    ::pthread_sigmask(SIG_BLOCK, nullptr, &blocked);
    return sigismember(&blocked, SIGURG) == 1;
}

void on_pad_vibration(void *context, const apkrt_pad_vibration *vibration) {
    CHECK(context == &seen);
    const std::lock_guard<std::mutex> hold(seen_lock);
    seen.push_back({*vibration, runtime_signal_blocked()});
}

/// The calls seen since the last take, in order.
std::vector<Seen> take() {
    const std::lock_guard<std::mutex> hold(seen_lock);
    return std::exchange(seen, {});
}

void on_end(void *, int) {}

/// The one session of the process, begun once with the pad handler.
void ensure_begun() {
    static const bool ok = [] {
        apkrt_session session{};
        session.context = &seen;
        session.end = on_end;
        session.pad_vibration = on_pad_vibration;
        return apkrt_session_begin(&session) == 0;
    }();
    CHECK(ok);
}

/// A pattern of `count` steps on pad 3 with token 11, each step's duration and amplitudes from its index; the steps
/// past count hold leftovers the host must not see.
apkrt_pad_vibration pattern(std::int32_t count, std::int32_t repeat) {
    apkrt_pad_vibration vibration;
    std::memset(&vibration, 0x5a, sizeof vibration);  // leftovers everywhere
    vibration.device_id = 3;
    vibration.token = 11;
    vibration.repeat = repeat;
    vibration.count = count;
    for (std::int32_t step = 0; step < count && step < APKRT_PAD_VIBRATION_STEPS; ++step) {
        const auto index = static_cast<std::size_t>(step);
        vibration.durations_ms[index] = 100 + step;
        vibration.strong[index] = static_cast<std::uint8_t>(255 - step);
        vibration.weak[index] = static_cast<std::uint8_t>(step);
    }
    return vibration;
}

long vibrate(const apkrt_pad_vibration &vibration) {
    return call(APKRT_NR_SESSION_REQUEST, APKRT_REQUEST_PAD_VIBRATE, address(&vibration));
}

}  // namespace

TEST(a_checked_pattern_reaches_the_host_as_it_was_with_the_rest_zeroed) {
    ensure_begun();
    take();
    const auto shot = pattern(1, -1);
    CHECK(vibrate(shot) == 0);
    const auto wave = pattern(APKRT_PAD_VIBRATION_STEPS, 1);
    CHECK(vibrate(wave) == 0);
    const auto calls = take();
    CHECK(calls.size() == 2);
    if (calls.size() != 2) return;
    const auto &one = calls[0].vibration;
    CHECK(one.device_id == 3 && one.token == 11 && one.repeat == -1 && one.count == 1);
    CHECK(one.durations_ms[0] == 100 && one.strong[0] == 255 && one.weak[0] == 0);
    bool rest_zero = true;
    for (std::size_t step = 1; step < APKRT_PAD_VIBRATION_STEPS; ++step) {
        rest_zero = rest_zero && one.durations_ms[step] == 0 && one.strong[step] == 0 && one.weak[step] == 0;
    }
    CHECK(rest_zero);  // the guest's leftovers past count stayed with the guest
    CHECK(std::memcmp(&calls[1].vibration, &wave, sizeof wave) == 0);  // a full pattern, byte for byte
    CHECK(calls[0].signal_blocked && calls[1].signal_blocked);
}

TEST(a_bad_pattern_is_refused_and_reaches_no_host) {
    ensure_begun();
    take();
    auto bad = pattern(3, -1);
    bad.device_id = 0;
    CHECK(vibrate(bad) == -einval);  // no device
    bad.device_id = -1;
    CHECK(vibrate(bad) == -einval);  // Android's own virtual keyboard's ID
    CHECK(vibrate(pattern(0, -1)) == -einval);                              // no step
    CHECK(vibrate(pattern(APKRT_PAD_VIBRATION_STEPS + 1, -1)) == -einval);  // 101 steps
    CHECK(vibrate(pattern(3, 3)) == -einval);                               // a repeat past the last step
    CHECK(vibrate(pattern(3, -2)) == -einval);                              // a repeat below -1
    auto negative = pattern(3, 0);
    negative.durations_ms[2] = -1;
    CHECK(vibrate(negative) == -einval);  // a step that lasts less than nothing
    auto late = pattern(3, -1);
    late.durations_ms[3] = -1;
    CHECK(vibrate(late) == 0);  // past count is not checked, and the host gets 0 there
    CHECK(call(APKRT_NR_SESSION_REQUEST, APKRT_REQUEST_PAD_VIBRATE, 0) == -efault);
    const auto page = static_cast<std::size_t>(::getpagesize());
    void *gone = ::mmap(nullptr, page, PROT_NONE, MAP_PRIVATE | MAP_ANON, -1, 0);
    CHECK(gone != MAP_FAILED);
    if (gone != MAP_FAILED) {
        CHECK(call(APKRT_NR_SESSION_REQUEST, APKRT_REQUEST_PAD_VIBRATE, address(gone)) == -efault);
        ::munmap(gone, page);
    }
    const auto calls = take();
    CHECK(calls.size() == 1);  // only the good one with a leftover past count
    if (calls.size() == 1) CHECK(calls[0].vibration.durations_ms[3] == 0);
}

TEST(a_cancel_reaches_the_host_with_its_device_and_token) {
    ensure_begun();
    take();
    CHECK(call(APKRT_NR_SESSION_REQUEST, APKRT_REQUEST_PAD_VIBRATE_CANCEL, 3, 11) == 0);
    CHECK(call(APKRT_NR_SESSION_REQUEST, APKRT_REQUEST_PAD_VIBRATE_CANCEL, 0, 11) == -einval);
    CHECK(call(APKRT_NR_SESSION_REQUEST, APKRT_REQUEST_PAD_VIBRATE_CANCEL, 0x80000000ull, 11) == -einval);
    const auto calls = take();
    CHECK(calls.size() == 1);
    if (calls.size() != 1) return;
    const auto &cancel = calls[0].vibration;
    CHECK(cancel.device_id == 3 && cancel.token == 11 && cancel.count == 0 && cancel.repeat == -1);
    CHECK(cancel.durations_ms[0] == 0 && cancel.strong[0] == 0 && cancel.weak[0] == 0);
    CHECK(calls[0].signal_blocked);
}

int main() { return apk::testing::run_all(); }
