// Ours: plays an AudioTrack's frames faster, slower, higher or lower, as Android's mixer does for setPlaybackParams and
// setPlaybackRate: first the time stretch by the speed, which keeps the pitch, then the resampling to the stream's rate
// by the pitch and the playback rate. Interleaved float samples; no locks and no clock, so the caller's lock holds it,
// and no memory after the constructor, since the stream's real-time thread calls it.
//
// The stretch is a waveform similarity overlap-add: each block of 10 ms fades from the frames that would come next to
// those around the place the speed asks for, at the offset within 8 ms where both look most alike, so periods down to
// about 60 Hz stay whole. The resampling is a windowed sinc, with its cutoff below the lower of the two rates.
#pragma once

#include <stddef.h>

#include <algorithm>
#include <cmath>
#include <vector>

namespace android {

class AudioStretch {
public:
    AudioStretch(int channels, int rate)
        : channels_(static_cast<size_t>(channels)),
          block_(std::max<size_t>(static_cast<size_t>(rate) / 100, 16)),
          reach_(std::max<size_t>(static_cast<size_t>(rate) / 125, 8)) {
        for (size_t at = 0; at < kSincSteps * kHalf + 2; ++at) {
            const double x = static_cast<double>(at) / kSincSteps;
            const double window = x >= kHalf ? 0 : 0.5 + 0.5 * std::cos(kPi * x / kHalf);
            sinc_.push_back(static_cast<float>(x == 0 ? 1 : std::sin(kPi * x) / (kPi * x) * window));
        }
        // A block's source reaches as far as the highest speed asks for, and as much again may follow an end that was
        // none; the stretched frames are what the filter keeps on both sides and one piece more.
        const size_t most = 2 * ((static_cast<size_t>(kFastest) + 2) * block_ + 2 * reach_ + 2);
        source_.reserve(most * channels_);
        ready_.reserve((most + 2 * kMostTaps + 2) * channels_);
    }

    /// `speed`: source frames for each stretched one, 0.01 to 20. `step`: stretched frames for each one of the stream.
    void set(double speed, double step) {
        const bool was = stretches();
        speed_ = std::min(speed, kFastest);
        step_ = step;
        if (stretches() && !was) target_ = static_cast<double>(next_);
    }

    /// How many more source frames the next piece needs, never 0.
    size_t wanted() const {
        const size_t need = stretches() ? look_ahead() : next_ + block_;
        return std::max<size_t>(need > source_frames() ? need - source_frames() : 0, 1);
    }

    /// Room for `frames` source frames at the end of those held; the caller fills it.
    float *add(size_t frames) {
        ended_ = false;
        source_.resize(source_.size() + frames * channels_);
        return source_.data() + source_.size() - frames * channels_;
    }

    /// No source frame comes for now: what is held plays out, followed by silence.
    void end() { ended_ = true; }

    /// Whether `end` was called and everything held has been taken.
    bool drained() const { return exhausted() && phase_ >= static_cast<double>(ready_frames()); }

    void reset() {
        source_.clear();
        ready_.clear();
        next_ = 0;
        target_ = 0;
        phase_ = 0;
        ended_ = false;
    }

    /// Up to `frames` frames of the stream; fewer when source frames are missing.
    size_t take(float *out, size_t frames) {
        size_t done = 0;
        while (done < frames) {
            const size_t made = resample(out + done * channels_, frames - done);
            done += made;
            if (done == frames || (made == 0 && !advance())) break;
        }
        return done;
    }

private:
    static constexpr double kPi = 3.14159265358979323846;
    static constexpr double kFastest = 20;     // AudioTrack's highest speed
    static constexpr size_t kHalf = 16;        // the sinc's zero crossings on each side
    static constexpr size_t kSincSteps = 256;  // table entries for each of them
    static constexpr size_t kMostTaps = 128;   // on each side, however low the cutoff
    static constexpr double kUnheard = 8;      // from this step on nobody hears the seams, and there are most of them

    bool stretches() const { return std::fabs(speed_ - 1) > 1e-6; }
    size_t source_frames() const { return source_.size() / channels_; }
    size_t ready_frames() const { return ready_.size() / channels_; }

    /// Whether no source frame is left and none comes.
    bool exhausted() const {
        return ended_ && next_ >= source_frames() && (!stretches() || target_ >= static_cast<double>(source_frames()));
    }

    /// The source frames the next stretched block reads up to.
    size_t look_ahead() const {
        return std::max(next_, static_cast<size_t>(target_) + reach_ + 1) + block_;
    }

    /// Moves source frames to `ready_`, stretched. False when some are missing.
    bool advance() {
        if (!stretches()) {
            const size_t held = source_frames();
            if (held <= next_) return false;
            ready_.insert(ready_.end(), source_.begin() + static_cast<ptrdiff_t>(next_ * channels_), source_.end());
            next_ = held;
            target_ = static_cast<double>(next_);
            forget();
            return true;
        }
        if (source_frames() < look_ahead()) {
            if (!ended_ || exhausted()) return false;
            // The last frames: silence behind them, which `drained` does not count.
            const size_t held = source_frames(), padded = look_ahead();
            source_.resize(padded * channels_);
            stretch();
            source_.resize(held * channels_);
            // More may follow an end that was none: from the first frame after these.
            next_ = std::min(next_, held);
            target_ = std::min(target_, static_cast<double>(held));
            forget();
            return true;
        }
        stretch();
        forget();
        return true;
    }

    /// One block: from the frames at `next_` to those most like them around `target_`.
    void stretch() {
        const size_t at = most_alike();
        const size_t start = ready_.size();
        ready_.resize(start + block_ * channels_);
        for (size_t frame = 0; frame < block_; ++frame) {
            const float in = static_cast<float>(0.5 - 0.5 * std::cos(kPi * (static_cast<double>(frame) + 0.5) /
                                                                     static_cast<double>(block_)));
            for (size_t channel = 0; channel < channels_; ++channel) {
                const float from = source_[(next_ + frame) * channels_ + channel];
                const float to = source_[(at + frame) * channels_ + channel];
                ready_[start + frame * channels_ + channel] = from + (to - from) * in;
            }
        }
        next_ = at + block_;
        target_ += static_cast<double>(block_) * speed_;
    }

    /// How alike the blocks at `next_` and `at` are, of every `skip`th frame: their correlation over the second's size.
    float alike(size_t at, size_t skip) const {
        float product = 0, energy = 1e-9f;
        const float *from = source_.data() + next_ * channels_, *to = source_.data() + at * channels_;
        for (size_t frame = 0; frame < block_; frame += skip, from += skip * channels_, to += skip * channels_) {
            for (size_t channel = 0; channel < channels_; ++channel) {
                product += from[channel] * to[channel];
                energy += to[channel] * to[channel];
            }
        }
        return product / std::sqrt(energy);
    }

    size_t most_alike() const {
        const size_t middle = static_cast<size_t>(target_);
        if (step_ > kUnheard) return middle;
        const size_t first = middle > reach_ ? middle - reach_ : 0, last = middle + reach_;
        const size_t skip = std::max<size_t>(block_ / 120, 1);
        size_t best = middle;
        float most = alike(middle, skip);
        const auto look = [&](size_t from, size_t to, size_t by, size_t every) {
            for (size_t at = from; at <= to; at += by) {
                const float value = alike(at, every);
                if (value > most) most = value, best = at;
            }
        };
        look(first, last, skip, skip);
        if (skip > 1) {
            most = alike(best, 1);
            look(best > first + skip ? best - skip : first, std::min(best + skip, last), 1, 1);
        }
        return best;
    }

    /// Drops the source frames that no later block reads.
    void forget() {
        const size_t back = stretches() ? static_cast<size_t>(target_) : next_;
        const size_t kept = std::min(next_, back > reach_ ? back - reach_ : 0);
        const size_t gone = stretches() ? kept : next_;
        if (gone == 0) return;
        source_.erase(source_.begin(), source_.begin() + static_cast<ptrdiff_t>(gone * channels_));
        next_ -= gone;
        target_ = std::max(target_ - static_cast<double>(gone), 0.0);
    }

    /// Frames of the stream from the stretched ones; 0 when the filter reaches past them.
    size_t resample(float *out, size_t frames) {
        const size_t ready = ready_frames();
        size_t done = 0;
        if (step_ == 1 && phase_ == std::floor(phase_)) {
            const size_t from = std::min(static_cast<size_t>(phase_), ready);
            done = std::min(frames, ready - from);
            std::copy_n(ready_.begin() + static_cast<ptrdiff_t>(from * channels_), done * channels_, out);
            phase_ += static_cast<double>(done);
        } else {
            const double cutoff = 0.95 / std::max(step_, 1.0);
            const size_t taps = std::min(static_cast<size_t>(std::ceil(kHalf / cutoff)), kMostTaps);
            const bool last = exhausted();
            for (; done < frames; ++done, phase_ += step_) {
                const size_t middle = static_cast<size_t>(phase_);
                if (middle >= ready || (!last && middle + taps >= ready)) break;
                filter(out + done * channels_, middle, phase_ - static_cast<double>(middle), cutoff, taps);
            }
        }
        const size_t past = std::min(static_cast<size_t>(phase_), ready);
        const size_t gone = past > kMostTaps ? past - kMostTaps : 0;
        if (gone > 0 && (gone > 4096 || done == 0)) {
            ready_.erase(ready_.begin(), ready_.begin() + static_cast<ptrdiff_t>(gone * channels_));
            phase_ -= static_cast<double>(gone);
        }
        return done;
    }

    void filter(float *out, size_t middle, double part, double cutoff, size_t taps) const {
        std::fill_n(out, channels_, 0.0f);
        const size_t ready = ready_frames();
        const size_t first = middle + 1 > taps ? middle + 1 - taps : 0, last = std::min(middle + taps, ready - 1);
        float sum = 0;
        for (size_t at = first; at <= last; ++at) {
            const double away = std::fabs(static_cast<double>(at) - static_cast<double>(middle) - part) * cutoff;
            if (away >= static_cast<double>(kHalf)) continue;
            const double place = away * kSincSteps;
            const size_t entry = static_cast<size_t>(place);
            const float past = static_cast<float>(place - static_cast<double>(entry));
            const float weight = sinc_[entry] + (sinc_[entry + 1] - sinc_[entry]) * past;
            sum += weight;
            for (size_t channel = 0; channel < channels_; ++channel) {
                out[channel] += ready_[at * channels_ + channel] * weight;
            }
        }
        // Where the last frame cuts the filter off, silence follows, and the gain is the whole filter's; before the
        // first one there may have been sound that never came here, as at a first change while the track plays.
        const float gain = middle + taps >= ready ? static_cast<float>(cutoff) : 1 / sum;
        for (size_t channel = 0; channel < channels_; ++channel) out[channel] *= gain;
    }

    const size_t channels_;
    const size_t block_, reach_;  // frames
    std::vector<float> sinc_;
    double speed_ = 1, step_ = 1;
    std::vector<float> source_;  // the source frames still needed
    size_t next_ = 0;            // of them, the one that follows the last played
    double target_ = 0;          // and the one the speed asks for next
    std::vector<float> ready_;   // stretched frames
    double phase_ = 0;           // of them, the stream's next
    bool ended_ = false;
};

}  // namespace android
