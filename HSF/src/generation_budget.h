#pragma once

#include <algorithm>
#include <array>
#include <cmath>

namespace hsf::fractional {

inline double PacingTarget(double requested, double native_target, double refresh) {
  if (!std::isfinite(native_target) || native_target <= 0) return 0;
  const double target = std::min(requested, native_target);
  return std::isfinite(refresh) && refresh > 0 ? std::min(target, refresh) : target;
}

// Compare averages of two adjacent groups of presents. Driver pacing may
// move an individual Present to an adjacent output slot without changing
// the cadence of the application that supplies the real frames.
class RenderCadence {
 public:
  void Observe(double gap_ms) {
    const auto midpoint = (next_ + samples_.size() / 2) % samples_.size();
    older_ += samples_[midpoint] - samples_[next_];
    recent_ += gap_ms - samples_[midpoint];
    samples_[next_] = gap_ms;
    next_ = (next_ + 1) % samples_.size();
    count_ = std::min(samples_.size(), count_ + 1);
  }

  bool Stable() const {
    return count_ == samples_.size() && std::abs(recent_ - older_) <= .12 * older_;
  }
  double Period() const { return (recent_ + older_) / samples_.size(); }
  void Reset() { *this = {}; }

 private:
  std::array<double, 24> samples_{};
  size_t next_ = 0, count_ = 0;
  double older_ = 0, recent_ = 0;
};

// There is no FPS cap field in the pinned selector. Reflex can report
// render periods quantized to its output interval. Recognize that interval
// when different slot counts agree, or a repeated native period matches
// the real-frame period during a sustained pacing wait.
// The driver still owns waits, delivery and presentation.
class DriverPacingInterval {
 public:
  double Observe(double refresh, double native_us, bool reflex_driven, unsigned paced_slots = 0) {
    if (!reflex_driven || !std::isfinite(refresh) || refresh < 20 || std::abs(refresh_ - refresh) > .5)
      Reset();
    if (!reflex_driven || !std::isfinite(refresh) || refresh < 20) return 0;
    refresh_ = refresh;
    if (period_us_ > 0 && ++age_ > 120) {
      Reset();
      refresh_ = refresh;
    }
    const double display_us = 1000000.0 / refresh;
    const double slots = std::round(native_us / display_us);
    if (slots >= 1 && slots <= bins_.size()) {
      const double sample = native_us / slots;
      if (period_us_ > 0 && Close(period_us_, sample)) age_ = 0;
      if (sample > 1.01 * display_us && sample < 1.10 * display_us)
        Record(static_cast<size_t>(slots) - 1, sample, static_cast<unsigned>(slots) == paced_slots);
    }
    return period_us_ > 0 ? 1000000.0 / period_us_ : 0;
  }
  void Reset() { *this = {}; }

 private:
  struct Bin { double period = 0; unsigned matches = 0; };
  static bool Close(double a, double b) { return std::abs(a - b) <= .002 * a; }

  void Record(size_t index, double sample, bool matched_group) {
    auto& bin = bins_[index];
    if (!bin.matches) bin.period = sample;
    if (!Close(bin.period, sample)) {
      --bin.matches;
      return;
    }
    bin.period += (sample - bin.period) * .20;
    bin.matches = std::min(bin.matches + 1, 8u);
    if (matched_group && index > 0 && bin.matches >= 8) {
      period_us_ = bin.period;
      return;
    }
    if (bins_[0].matches < 3) return;
    for (size_t i = 1; i < bins_.size(); ++i) {
      if (bins_[i].matches >= 3 && Close(bins_[0].period, bins_[i].period)) {
        period_us_ = (bins_[0].period + bins_[i].period) * .5;
        return;
      }
    }
  }

  std::array<Bin, 6> bins_{};
  double refresh_ = 0, period_us_ = 0;
  unsigned age_ = 0;
};

struct ThroughputSample {
  double ratio = 0;
  double real_fps = 0;
  double output_fps = 0;
  double work_ms = 0;
  double wait_ms = 0;
};

// An integer Reflex cadence can hold a game below its demonstrated render
// rate. Try its previous render rate when the loss is dominated by waits.
// Let a workload that cannot sustain the lower ratio resume normal control.
class RenderPacingRecovery {
 public:
  void Observe(const ThroughputSample& sample, double target, bool driver_paces) {
    if (sample.real_fps <= 0 || target <= 0) return;
    const double period = 1000.0 / sample.real_fps;
    const bool paced = driver_paces && sample.wait_ms >= .60 * period;
    if (trial_fps_ > 0) {
      const bool recovered = sample.real_fps >= .95 * trial_fps_ &&
                             sample.real_fps > 1.04 * trial_start_fps_;
      if (recovered || ++trial_windows_ >= 4) {
        if (!recovered) failed_fps_ = sample.real_fps;
        trial_fps_ = 0;
        if (recovered) Remember(sample);
      }
      return;
    }
    if (!paced) {
      Remember(sample);
      failed_fps_ = 0;
      paced_windows_ = 0;
      return;
    }
    if (failed_fps_ > 0 && std::abs(sample.real_fps - failed_fps_) < .10 * failed_fps_) return;
    const bool previously_faster = reference_.real_fps > 1.08 * sample.real_fps &&
                                   sample.work_ms <= reference_.work_ms + 2;
    const bool cold_start = reference_.real_fps == 0 && sample.ratio >= 2.8 &&
                            sample.wait_ms >= .75 * period;
    if (!(previously_faster || cold_start)) {
      paced_windows_ = 0;
      return;
    }
    if (++paced_windows_ < 2) return;
    trial_start_fps_ = sample.real_fps;
    trial_fps_ = previously_faster ? reference_.real_fps : target / std::max(2.0, sample.ratio - .5);
    trial_windows_ = paced_windows_ = 0;
  }

  double Limit(double ratio, double target) const {
    return trial_fps_ > 0 ? std::min(ratio, target / trial_fps_) : ratio;
  }
  bool Active() const { return trial_fps_ > 0; }
  void StopTrial() { trial_fps_ = failed_fps_ = 0; trial_windows_ = paced_windows_ = 0; }

 private:
  void Remember(const ThroughputSample& sample) {
    if (reference_.real_fps == 0 || sample.real_fps >= .97 * reference_.real_fps) reference_ = sample;
  }

  ThroughputSample reference_;
  double trial_fps_ = 0, trial_start_fps_ = 0, failed_fps_ = 0;
  unsigned trial_windows_ = 0, paced_windows_ = 0;
};

// Compare the result of increasing generation to a recent operating point.
// A fall in measured render FPS does not, by itself, justify another increase.
class GenerationBudget {
 public:
  void Observe(const ThroughputSample& sample, double target) {
    if (target <= 0) return;
    if (sample.ratio < 2 || sample.real_fps <= 0 || sample.output_fps < sample.real_fps) return;
    // A transition window may include the previous request or fail to present
    // every scheduled frame. It cannot establish the cost of the new ratio.
    if (std::abs(sample.output_fps / sample.real_fps - sample.ratio) > .18) return;
    if (ceiling_ > 0) {
      if (sample.ratio > ceiling_ + .035) return;  // Wait for the lower request to take effect.
      // Compare at the previous ratio. A render slowdown that persists after
      // backing off can be treated as a genuine change in the input workload.
      if (!at_limit_.ratio) at_limit_ = reference_;
      const double change = std::abs(sample.work_ms - at_limit_.work_ms);
      const bool workload_changed = change >= std::max(1.5, at_limit_.work_ms * .10);
      const bool wait_recovered = at_limit_.wait_ms - sample.wait_ms >= std::max(.7, at_limit_.wait_ms * .30);
      changed_windows_ = workload_changed || wait_recovered ? changed_windows_ + 1 : 0;
      if (changed_windows_ >= 2 || sample.output_fps >= target * .985) {
        Reset();
        reference_ = sample;
      }
      return;
    }
    if (!reference_.ratio || sample.ratio < reference_.ratio - .06) {
      reference_ = sample;
      lost_windows_ = 0;
      return;
    }
    const double rise = sample.ratio - reference_.ratio;
    if (rise < .12) {
      // Refresh the reference for normal workload changes at an essentially steady multiplier.
      if (std::abs(rise) <= .035) {
        reference_ = sample;
        lost_windows_ = 0;
      }
      return;
    }

    const double expected_gain = reference_.real_fps * rise;
    const double actual_gain = sample.output_fps - reference_.output_fps;
    const bool render_lost = sample.real_fps < reference_.real_fps * .97;
    const bool output_short = sample.output_fps < target * .985;
    const bool ineffective = actual_gain < std::max(.6, .40 * expected_gain);
    if (render_lost && output_short && ineffective) {
      // Hold the tested ratio while confirming a marginal slowdown. A large
      // real-frame loss warrants going straight back to the last good ratio.
      ++lost_windows_;
      if (lost_windows_ >= 2 || sample.real_fps < reference_.real_fps * .90) {
        ceiling_ = reference_.ratio;
      } else {
        trial_ = sample.ratio;
      }
      return;
    }
    lost_windows_ = 0;
    reference_ = sample;
  }

  double Limit(double goal) const {
    if (ceiling_ > 0) return std::min(ceiling_, goal);
    return lost_windows_ ? std::min(trial_, goal) : goal;
  }
  bool Limited() const { return ceiling_ > 0; }
  double Ceiling() const { return ceiling_; }
  void Reset() { *this = {}; }

 private:
  ThroughputSample reference_, at_limit_;
  double ceiling_ = 0, trial_ = 0;
  unsigned changed_windows_ = 0, lost_windows_ = 0;
};
}  // namespace hsf::fractional
