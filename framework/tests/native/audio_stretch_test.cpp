// The time stretch and the resampling of AudioTrack's playback parameters (native/android_runtime/audio_stretch.h) on
// tones: their length, pitch and loudness, the seams of a change while it plays, frames unchanged at speed 1, and no
// memory taken once it is made, since the stream's real-time thread runs it.
#include "audio_stretch.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

#include <new>
#include <string>
#include <vector>

namespace {
size_t allocations = 0;
}

void *operator new(size_t size) {
    ++allocations;
    if (void *made = malloc(size)) return made;
    throw std::bad_alloc();
}
void operator delete(void *gone) noexcept { free(gone); }
void operator delete(void *gone, size_t) noexcept { free(gone); }

namespace {

constexpr int kRate = 48000;
constexpr double kTurn = 6.283185307179586;
int failures = 0;

void check(bool good, const char *what, double got) {
    if (good) return;
    printf("FAIL %s: %f\n", what, got);
    ++failures;
}

std::vector<float> tone(double hertz, size_t frames, int channels = 1, int rate = kRate) {
    std::vector<float> out;
    for (size_t frame = 0; frame < frames; ++frame) {
        for (int channel = 0; channel < channels; ++channel) {
            const double turns = hertz * static_cast<double>(frame) / rate;
            out.push_back(static_cast<float>(0.5 / (channel + 1) * std::sin(kTurn * turns)));
        }
    }
    return out;
}

/// Everything `stretch` makes of `source`, pulled 480 frames at a time as the track's stream pulls.
std::vector<float> play(android::AudioStretch &stretch, const std::vector<float> &source, int channels = 1,
                        size_t change_at = SIZE_MAX, double speed = 1, double step = 1) {
    const size_t width = static_cast<size_t>(channels), frames = source.size() / width;
    std::vector<float> out, piece(480 * width);
    size_t read = 0;
    while (!stretch.drained() && out.size() < source.size() * 200 + 100000) {
        if (read >= change_at) stretch.set(speed, step), change_at = SIZE_MAX;
        const size_t made = stretch.take(piece.data(), 480);
        out.insert(out.end(), piece.begin(), piece.begin() + static_cast<ptrdiff_t>(made * width));
        if (made == 480) continue;
        const size_t count = std::min(stretch.wanted(), frames - read);
        if (count == 0) {
            stretch.end();
            continue;
        }
        std::copy_n(source.begin() + static_cast<ptrdiff_t>(read * width), count * width, stretch.add(count));
        read += count;
    }
    return out;
}

/// The tone's frequency between a quarter and three quarters of the way, by its rising zero crossings.
double hertz_of(const std::vector<float> &sound, int rate = kRate) {
    double first = 0, last = 0;
    int count = -1;
    for (size_t at = sound.size() / 4 + 1; at < sound.size() * 3 / 4; ++at) {
        if (sound[at - 1] >= 0 || sound[at] < 0) continue;
        last = static_cast<double>(at) - sound[at] / static_cast<double>(sound[at] - sound[at - 1]);
        if (++count == 0) first = last;
    }
    return count > 0 ? count * rate / (last - first) : 0;
}

double loudness(const std::vector<float> &sound) {
    double sum = 0;
    for (size_t at = sound.size() / 4; at < sound.size() * 3 / 4; ++at) {
        sum += static_cast<double>(sound[at]) * sound[at];
    }
    return std::sqrt(sum / (static_cast<double>(sound.size()) / 2));
}

/// The largest step between two samples, which a click makes larger than the tone's own.
double steepest(const std::vector<float> &sound) {
    double most = 0;
    for (size_t at = 1; at < sound.size(); ++at) {
        most = std::max(most, std::fabs(static_cast<double>(sound[at]) - sound[at - 1]));
    }
    return most;
}

void a_tone_keeps_its_pitch_at_every_speed() {
    for (const double speed : {0.1, 0.5, 0.8, 1.25, 1.5, 2.0, 3.0, 6.0}) {
        for (const double hertz : {82.5, 440.0, 3000.0}) {  // whole turns, so that the end is no click
            android::AudioStretch stretch(1, kRate);
            stretch.set(speed, 1);
            const auto out = play(stretch, tone(hertz, kRate * 2));
            char what[96];
            snprintf(what, sizeof what, "speed %.2f, %.1f Hz", speed, hertz);
            const double seconds = static_cast<double>(out.size()) / kRate;
            check(std::fabs(seconds - 2 / speed) < 0.03 + 0.01 / speed, (std::string(what) + ": seconds").c_str(),
                  seconds);
            const double got = hertz_of(out);
            check(std::fabs(got - hertz) < hertz * 0.02, (std::string(what) + ": Hz").c_str(), got);
            const double loud = loudness(out);
            check(std::fabs(loud - 0.5 / std::sqrt(2.0)) < 0.03, (std::string(what) + ": loudness").c_str(), loud);
            const double step = steepest(out);
            check(step < 0.5 * kTurn * hertz / kRate * 1.3 + 0.01, (std::string(what) + ": a click").c_str(), step);
        }
    }
}

void the_step_changes_pitch_and_length_together() {
    for (const double step : {0.25, 0.5, 0.91875, 1.1, 2.0, 4.0}) {
        android::AudioStretch stretch(1, kRate);
        stretch.set(1, step);
        const auto out = play(stretch, tone(440, kRate * 2));
        check(std::fabs(static_cast<double>(out.size()) - kRate * 2 / step) < 8, "step: frames",
              static_cast<double>(out.size()));
        check(std::fabs(hertz_of(out) - 440 * step) < 0.5, "step: Hz", hertz_of(out));
        check(std::fabs(loudness(out) - 0.5 / std::sqrt(2.0)) < 0.005, "step: loudness", loudness(out));
    }
}

void a_pitch_alone_keeps_the_length() {
    for (const double pitch : {0.5, 1.5, 2.0}) {
        android::AudioStretch stretch(1, kRate);
        stretch.set(1 / pitch, pitch);
        const auto out = play(stretch, tone(440, kRate * 2));
        check(std::fabs(static_cast<double>(out.size()) / kRate - 2) < 0.05, "pitch: seconds",
              static_cast<double>(out.size()) / kRate);
        check(std::fabs(hertz_of(out) - 440 * pitch) < 440 * pitch * 0.02, "pitch: Hz", hertz_of(out));
    }
}

void a_tone_above_the_lower_rates_half_is_silent() {
    android::AudioStretch stretch(1, kRate);
    stretch.set(1, 2);
    const double loud = loudness(play(stretch, tone(15000, kRate)));
    check(loud < 0.001, "15 kHz an octave up", loud);
}

void nothing_changes_at_speed_1() {
    const auto source = tone(440, 10000, 2);
    android::AudioStretch stretch(2, kRate);
    check(play(stretch, source, 2) == source, "speed 1: the same frames", 0);
    stretch.reset();
    // Changed while it plays: the same frames up to the change.
    const auto out = play(stretch, source, 2, 5000, 1.5);
    check(std::equal(source.begin(), source.begin() + 2 * 4900, out.begin()), "the frames before a change", 0);
}

void a_change_while_it_plays_has_no_click() {
    const auto source = tone(440, kRate);
    for (const double speed : {0.5, 2.0}) {
        android::AudioStretch up(1, kRate), down(1, kRate);
        check(steepest(play(up, source, 1, kRate / 2, speed)) < 0.04, "a click at the change", speed);
        down.set(speed, 1);
        const auto out = play(down, source, 1, kRate / 2, 1);
        check(steepest(out) < 0.04, "a click at the change back", speed);
        const double seconds = static_cast<double>(out.size()) / kRate;
        check(std::fabs(seconds - (0.5 / speed + 0.5)) < 0.04, "changed back: seconds", seconds);
    }
}

void both_channels_stay_together() {
    android::AudioStretch stretch(2, kRate);
    stretch.set(1.7, 1.2);
    const auto out = play(stretch, tone(440, kRate, 2), 2);
    double most = 0;
    for (size_t at = 0; at + 1 < out.size(); at += 2) {
        most = std::max(most, std::fabs(static_cast<double>(out[at]) - 2.0 * out[at + 1]));
    }
    check(most < 1e-4, "the second channel is half the first", most);
}

void odd_sizes_and_rates_end() {
    for (const int rate : {4000, 11025, 192000}) {
        for (const size_t frames : {size_t{0}, size_t{1}, size_t{15}, size_t{16}, size_t{17}, size_t{1000}}) {
            for (const double speed : {0.01, 0.1, 1.0, 6.0, 20.0}) {
                for (const double step : {0.0001, 0.3, 1.0, 5.0, 256.0}) {
                    // The last block is a hundredth of a second, whatever is left.
                    if ((static_cast<double>(frames) / speed + rate / 50.0) / step > 100000) continue;
                    android::AudioStretch stretch(1, rate);
                    stretch.set(speed, step);
                    play(stretch, std::vector<float>(frames, 0.25f));
                    check(stretch.drained(), "drained", static_cast<double>(frames));
                }
            }
        }
    }
}

/// A track stopped and started again before its last frames are out: what the app writes then plays from its first
/// frame on.
void frames_after_an_unfinished_end_all_play() {
    for (const double speed : {0.5, 2.0, 6.0, 20.0}) {
        for (const double step : {1.0, 1.5}) {
            android::AudioStretch stretch(1, kRate);
            stretch.set(speed, step);
            std::vector<float> piece(480);
            for (size_t given = 0, left = 48000; given < 480 && left > 0;) {
                given += stretch.take(piece.data() + given, 480 - given);
                if (given == 480) break;
                const size_t count = std::min(stretch.wanted(), left);
                std::fill_n(stretch.add(count), count, 0.25f);
                left -= count;
            }
            stretch.end();
            stretch.take(piece.data(), 240);
            stretch.set(1, 1);
            // From here on a ramp, whose first frames must come out.
            std::vector<float> ramp;
            for (int frame = 0; frame < 9600; ++frame) ramp.push_back(1 + static_cast<float>(frame) / 9600);
            const std::vector<float> out = play(stretch, ramp);
            const auto first = std::find_if(out.begin(), out.end(), [](float value) { return value >= 1; });
            const auto frames = static_cast<double>(out.end() - first);
            check(frames >= 9600 - 480 && *first < 1.06f, "frames after an unfinished end", frames);
        }
    }
}

/// A track's stretcher is made with the first change of its rate, while it plays: no frame before it.
void the_first_change_while_it_plays_keeps_the_level() {
    for (const double step : {0.5, 1.5, 2.0, 4.0, 100.7}) {
        android::AudioStretch stretch(1, kRate);
        stretch.set(1, step);
        const std::vector<float> out = play(stretch, std::vector<float>(200000, 0.5f));
        const size_t until = out.size() - std::min<size_t>(out.size() / 2, 200);  // the end fades
        double lowest = 1, highest = 0;
        for (size_t at = 0; at < until; ++at) {
            lowest = std::min<double>(lowest, out[at]);
            highest = std::max<double>(highest, out[at]);
        }
        check(lowest > 0.49, "level after the first change", lowest);
        check(highest < 0.51, "level after the first change", highest);
    }
}

/// Two channels that are each other's opposite are as loud after the stretch as before it.
void opposite_channels_keep_their_loudness() {
    for (const double hertz : {100.0, 300.0, 500.0}) {
        std::vector<float> source;
        for (const float value : tone(hertz, 48000)) source.insert(source.end(), {value, -value});
        android::AudioStretch stretch(2, kRate);
        stretch.set(1.5, 1);
        const std::vector<float> out = play(stretch, source, 2);
        double sum = 0;
        for (const float value : out) sum += static_cast<double>(value) * value;
        const double loud = std::sqrt(sum / static_cast<double>(out.size()));
        check(loud > 0.34, "loudness of opposite channels", loud);
    }
}

/// As the track's stream pulls: every speed and step changes to every other while it plays, sometimes with an end at
/// each gap between the app's writes of noise, after which more comes before the last frame is out.
void no_memory_is_taken_while_it_plays() {
    const double speeds[] = {0.01, 1.0, 20.0, 0.5, 6.0}, steps[] = {1.0 / 512, 256.0, 1.0, 2.5};
    for (const int channels : {1, 2, 8}) {
        for (const int rate : {4000, 48000}) {
            const size_t width = static_cast<size_t>(channels);
            android::AudioStretch stretch(channels, rate);
            std::vector<float> piece(480 * width);
            uint32_t chance = 1;
            const size_t before = allocations;
            for (int change = 0; change < 60; ++change) {
                chance = chance * 1664525 + 1013904223;
                stretch.set(speeds[(chance >> 8) % 5], steps[(chance >> 16) % 4]);
                const bool stopped = (chance >> 24) % 4 == 0;
                for (int pull = 0; pull < 40; ++pull) {
                    chance = chance * 1664525 + 1013904223;
                    size_t left = (chance >> 12) % 4 == 0 ? 12000 : (chance >> 16) % 500;  // written since the last
                    for (size_t given = 0; given < 480;) {
                        given += stretch.take(piece.data() + given * width, 480 - given);
                        if (given == 480) break;
                        const size_t count = std::min(stretch.wanted(), left);
                        if (count == 0) {
                            if (!stopped) break;
                            stretch.end();
                            stretch.take(piece.data() + given * width, 480 - given);
                            break;
                        }
                        std::generate_n(stretch.add(count), count * width, [&chance] {
                            chance = chance * 1664525 + 1013904223;
                            return static_cast<float>(chance >> 16) / 65536 - 0.5f;
                        });
                        left -= count;
                    }
                }
                if (stretch.drained()) stretch.reset();
            }
            check(allocations == before, "memory taken while it plays", static_cast<double>(allocations - before));
        }
    }
}

}  // namespace

int main() {
    a_tone_keeps_its_pitch_at_every_speed();
    the_step_changes_pitch_and_length_together();
    a_pitch_alone_keeps_the_length();
    a_tone_above_the_lower_rates_half_is_silent();
    nothing_changes_at_speed_1();
    a_change_while_it_plays_has_no_click();
    both_channels_stay_together();
    odd_sizes_and_rates_end();
    frames_after_an_unfinished_end_all_play();
    the_first_change_while_it_plays_keeps_the_level();
    opposite_channels_keep_their_loudness();
    no_memory_is_taken_while_it_plays();
    printf("audio_stretch: 12 cases, %d failures\n", failures);
    return failures != 0;
}
