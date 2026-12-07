// A runtime helper thread must take no signal meant for a guest thread: a process-directed one (the SIGQUIT the ANR
// watchdog sends to ART's signal catcher, a guest's kill of its own process) goes to any thread that does not block
// it, and a guest handler that runs on a runtime thread finds no guest thread state. A thread that blocks its signals
// itself, as its first step, can still take one before that step; one made inside a SignalsBlocked scope cannot,
// as a new thread starts with its creator's mask.
#pragma once

#include <pthread.h>
#include <signal.h>

namespace apkrt {

/// Blocks every signal on the calling thread while it lives, then puts the thread's own mask back: a thread made
/// meanwhile is born with them all blocked. A signal that arrives for the calling thread meanwhile waits until then.
class SignalsBlocked {
public:
    SignalsBlocked() {
        sigset_t all;
        sigfillset(&all);
        ::pthread_sigmask(SIG_SETMASK, &all, &previous_);
    }
    ~SignalsBlocked() { ::pthread_sigmask(SIG_SETMASK, &previous_, nullptr); }
    SignalsBlocked(const SignalsBlocked &) = delete;
    SignalsBlocked &operator=(const SignalsBlocked &) = delete;

private:
    sigset_t previous_{};
};

}  // namespace apkrt
