// Checks ToneGenerator over libaaudio on the Mac (framework/native/patches/tonegenerator-over-aaudio.patch on
// frameworks/av's ToneGenerator.cpp, built by runtime/CMakeLists.txt with libutils' RefBase and vectors), with
// runtime/android/aaudio.cpp and the fake audio host of tests/aaudio_host, under AddressSanitizer in the macos
// preset: where its threads meet. Two generators at once; a tone started again right after its callback stopped the
// stream; a generator released while its tone plays; a stop that times out (nothing renders), after which the next
// start keeps the same stream while another thread asks for its session.
#include "check.h"
#include "aaudio_host/host.h"

#include <media/ToneGenerator.h>

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <thread>
#include <vector>

// What libcutils and liblog give ToneGenerator and libutils on Android: no system property is set here (so the
// region is CEPT's), and a failed assertion ends the test.
extern "C" int property_get(const char *, char *value, const char *default_value) {
    const char *text = default_value != nullptr ? default_value : "";
    std::strcpy(value, text);
    return static_cast<int>(std::strlen(text));
}

extern "C" void __android_log_assert(const char *condition, const char *tag, const char *format, ...) {
    std::fprintf(stderr, "%s: assertion failed: %s (%s)\n", tag != nullptr ? tag : "?",
                 condition != nullptr ? condition : "", format != nullptr ? format : "");
    std::abort();
}

namespace {

using namespace audio_host;
using namespace std::chrono_literals;
using android::sp;
using android::ToneGenerator;

constexpr audio_stream_type_t kMusic = 3;  // AUDIO_STREAM_MUSIC

/// The render block of the streams opened so far, every 5 ms on a thread of its own, keeping what each gave.
struct Renderer {
    std::atomic<bool> running{true};
    std::mutex lock;
    std::vector<std::vector<float>> heard;  // by the index of the host's opened streams
    std::thread thread;

    Renderer() {
        thread = std::thread([this] {
            while (running.load()) {
                std::vector<Opened> streams;
                {
                    std::lock_guard<std::mutex> hold(fake.lock);
                    streams = fake.opened;
                }
                for (std::size_t i = 0; i < streams.size(); ++i) {
                    const std::vector<float> frames = render(streams[i].handle, 240);
                    std::lock_guard<std::mutex> hold(lock);
                    if (heard.size() <= i) heard.resize(i + 1);
                    heard[i].insert(heard[i].end(), frames.begin(), frames.end());
                }
                std::this_thread::sleep_for(5ms);
            }
        });
    }

    ~Renderer() {
        running.store(false);
        thread.join();
    }

    /// Whether the stream the host opened as its `index`th gave a sound, not only zeros.
    bool sounded(std::size_t index) {
        std::lock_guard<std::mutex> hold(lock);
        if (heard.size() <= index) return false;
        for (float sample : heard[index]) {
            if (sample != 0.0f) return true;
        }
        return false;
    }
};

TEST(two_generators_play_at_once) {
    use_fake_host();
    Renderer renderer;
    sp<ToneGenerator> dial = new ToneGenerator(kMusic, 0.5f);
    sp<ToneGenerator> beep = new ToneGenerator(kMusic, 0.5f);
    CHECK(dial->isInited() && beep->isInited());
    CHECK(dial->getSessionId() > 0 && beep->getSessionId() > 0 && dial->getSessionId() != beep->getSessionId());
    CHECK(dial->startTone(ToneGenerator::TONE_DTMF_1, 200));
    CHECK(beep->startTone(ToneGenerator::TONE_PROP_BEEP, 200));
    CHECK(within(2'000ms, [&] { return renderer.sounded(0) && renderer.sounded(1); }));
    std::this_thread::sleep_for(250ms);
    dial.clear();
    beep.clear();
    std::lock_guard<std::mutex> hold(fake.lock);
    CHECK(fake.closed.size() == 2);
}

TEST(a_tone_starts_again_right_after_the_last_one_ended) {
    use_fake_host();
    Renderer renderer;
    sp<ToneGenerator> tones = new ToneGenerator(kMusic, 1.0f);
    int started = 0;
    for (int i = 0; i < 30; ++i) {
        // A 20 ms tone ends in its callback, which stops the stream; the next start comes about when it does.
        started += tones->startTone(ToneGenerator::TONE_PROP_BEEP, 20) ? 1 : 0;
        std::this_thread::sleep_for(std::chrono::milliseconds(15 + (i % 3) * 5));
    }
    CHECK(started == 30);
    CHECK(renderer.sounded(0));
    tones.clear();
    std::lock_guard<std::mutex> hold(fake.lock);
    CHECK(fake.opened.size() == 1 && fake.closed.size() == 1);
}

TEST(a_generator_released_while_its_tone_plays) {
    use_fake_host();
    Renderer renderer;
    sp<ToneGenerator> tones = new ToneGenerator(kMusic, 1.0f);
    CHECK(tones->startTone(ToneGenerator::TONE_DTMF_5));
    CHECK(within(1'000ms, [&] { return renderer.sounded(0); }));
    tones.clear();  // the destructor stops the tone and closes the stream, whose callback thread ends first
    std::lock_guard<std::mutex> hold(fake.lock);
    CHECK(fake.closed.size() == 1);
}

TEST(after_a_stop_that_timed_out_the_next_start_keeps_the_stream) {
    use_fake_host();
    sp<ToneGenerator> tones = new ToneGenerator(kMusic, 1.0f);
    const int session = tones->getSessionId();
    // Nothing renders: the callback fills the stream's buffer, then waits, and the stop's wait for it times out.
    CHECK(tones->startTone(ToneGenerator::TONE_DTMF_1));
    tones->stopTone();
    Renderer renderer;
    std::atomic<bool> asking{true};
    std::atomic<int> sessions{0};
    std::thread other([&] {
        while (asking.load()) sessions.fetch_add(tones->getSessionId() == session ? 1 : 0);
    });
    const bool started = tones->startTone(ToneGenerator::TONE_PROP_BEEP, 50);
    asking.store(false);
    other.join();
    CHECK(started);
    CHECK(sessions.load() > 0 && tones->getSessionId() == session);
    std::this_thread::sleep_for(100ms);
    tones.clear();
    std::lock_guard<std::mutex> hold(fake.lock);
    CHECK(fake.opened.size() == 1 && fake.closed.size() == 1);
}

}  // namespace

int main() {
    return apk::testing::run_all();
}
