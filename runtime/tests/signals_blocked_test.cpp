// SignalsBlocked (signals_blocked.h): a thread made inside its scope starts with every signal blocked, and the
// creator gets its own mask back after it, also when the thread cannot be made.
#include "signals_blocked.h"

#include "check.h"

#include <pthread.h>
#include <signal.h>

#include <initializer_list>
#include <stdexcept>
#include <thread>

namespace {

/// The signals a thread can block: all but SIGKILL and SIGSTOP.
bool blocks_all(const sigset_t &mask) {
    for (int number = 1; number < NSIG; ++number) {
        if (number == SIGKILL || number == SIGSTOP) continue;
        if (sigismember(&mask, number) != 1) return false;
    }
    return true;
}

bool same(const sigset_t &a, const sigset_t &b) {
    for (int number = 1; number < NSIG; ++number) {
        if (sigismember(&a, number) != sigismember(&b, number)) return false;
    }
    return true;
}

sigset_t current() {
    sigset_t mask;
    ::pthread_sigmask(SIG_SETMASK, nullptr, &mask);
    return mask;
}

void set_mask(std::initializer_list<int> signals) {
    sigset_t mask;
    sigemptyset(&mask);
    for (const int number : signals) sigaddset(&mask, number);
    ::pthread_sigmask(SIG_SETMASK, &mask, nullptr);
}

}  // namespace

TEST(a_thread_made_in_the_scope_starts_with_every_signal_blocked) {
    set_mask({});  // the creator blocks nothing, as a guest thread may
    sigset_t at_start;
    sigemptyset(&at_start);
    {
        const apkrt::SignalsBlocked blocked;
        std::thread([&at_start] { at_start = current(); }).join();
    }
    CHECK(blocks_all(at_start));
    std::thread outside([&at_start] { at_start = current(); });
    outside.join();
    CHECK(!blocks_all(at_start));  // without the scope, the creator's empty mask
}

TEST(the_creator_gets_its_own_mask_back) {
    set_mask({SIGUSR1, SIGPIPE});
    const sigset_t before = current();
    {
        const apkrt::SignalsBlocked blocked;
        CHECK(blocks_all(current()));
    }
    CHECK(same(current(), before));
    try {
        const apkrt::SignalsBlocked blocked;
        throw std::runtime_error("no thread");
    } catch (const std::runtime_error &) {
    }
    CHECK(same(current(), before));
    set_mask({});
}

int main() { return apk::testing::run_all(); }
