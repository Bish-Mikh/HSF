#pragma once

#include "dfg_clamp_policy.h"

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
  bool Ready() const { return count_ == samples_.size(); }
  void Reset() { *this = {}; }

 private:
  std::array<double, 24> samples_{};
  size_t next_ = 0, count_ = 0;
  double older_ = 0, recent_ = 0;
};

struct ThroughputSample;

// There is no FPS cap field in the pinned selector. Reflex can report
// render periods quantized to its output interval. Recognize that interval
// when different slot counts agree, a sustained pacing wait confirms it,
// or both native timing and render cadence agree on a quantized group.
// The driver still owns waits, delivery and presentation.
class DriverPacingInterval {
 public:
  void NoteVerifiedFullPair(double target,double real,double submitted) {
    if (refresh_>0 && real>0 && std::abs(target/refresh_-1.)<.005 &&
        std::abs(submitted/refresh_-1.)<.005 && std::abs(submitted/real-2.)<.005)
      full_pair_verified_=true;
  }
  double Observe(double refresh, double native_us, bool reflex_driven, unsigned paced_slots = 0,
                 unsigned steady_slots = 0) {
    if (!reflex_driven || !std::isfinite(refresh) || refresh < 20 || std::abs(refresh_ - refresh) > .5)
      Reset();
    if (!reflex_driven || !std::isfinite(refresh) || refresh < 20) return 0;
    refresh_ = refresh;
    if (period_us_ > 0 && !confirmed_ && ++age_ > 120) {
      const bool full_pair_verified=full_pair_verified_;
      Reset();
      full_pair_verified_=full_pair_verified;
      refresh_ = refresh;
    }
    const double display_us = 1000000.0 / refresh;
    const double slots = std::round(native_us / display_us);
    bool steady_group = false;
    if (slots >= 1 && slots <= bins_.size()) {
      const double sample = native_us / slots;
      if (period_us_ > 0 && Close(period_us_, sample)) age_ = 0;
      const auto group_slots = static_cast<unsigned>(slots);
      const bool below_refresh = sample > 1.01 * display_us && sample < 1.10 * display_us;
      const bool ambiguous_pair=full_pair_verified_ && group_slots==2 && below_refresh;
      if (below_refresh && !confirmed_)
        Record(group_slots - 1, sample, group_slots == paced_slots && !ambiguous_pair);
      const bool at_refresh = Close(display_us, sample);
      steady_group = !ambiguous_pair && group_slots == steady_slots &&
                     (below_refresh || (at_refresh && (confirmed_ || group_slots >= 2)));
    }
    if (!steady_group && steady_slots >= 2 && steady_slots <= bins_.size() &&
        IsReflexSyncPeriod(native_us, steady_slots, refresh)) {
      steady_group = true;
    }
    if (!confirmed_ && steady_slots >= 2 && steady_slots <= bins_.size() &&
        IsReflexSyncPeriod(native_us, steady_slots, refresh)) {
      if (steady_slots == reflex_sync_slots_) {
        ++reflex_sync_matches_;
      } else {
        reflex_sync_slots_ = steady_slots;
        reflex_sync_matches_ = 1;
      }
      if (reflex_sync_matches_ >= 16u) {
        const bool full_pair_verified = full_pair_verified_;
        Reset();
        full_pair_verified_ = full_pair_verified;
        refresh_ = refresh;
        refresh_cap_confirmed_ = true;
        return 0;
      }
    } else {
      reflex_sync_matches_ = 0;
      reflex_sync_slots_ = 0;
    }
    if (steady_group) RecordSteadyGroup(native_us, steady_slots, display_us);
    else steady_matches_ = 0;
    return period_us_ > 0 ? 1000000.0 / period_us_ : 0;
  }
  bool RefreshCapConfirmed() const { return refresh_cap_confirmed_; }
  bool ObserveFullRefreshThroughput(double refresh, const ThroughputSample& sample,
                                    bool reflex_driven);
  void Reset() { *this = {}; }

 private:
  struct Bin { double period = 0; unsigned matches = 0; };
  static bool Close(double a, double b) { return std::abs(a - b) <= .002 * a; }

  void RecordSteadyGroup(double native_us, unsigned slots, double display_us) {
    // Reflex may sleep outside Present. Require timing within a few
    // microseconds over consecutive real frames before using this evidence.
    const double tolerance_us = std::max(4.0, 2.0 * static_cast<double>(slots));
    if (!steady_matches_ || slots != steady_slots_ || std::abs(native_us - steady_us_) > tolerance_us) {
      steady_us_ = native_us;
      steady_slots_ = slots;
      steady_matches_ = 1;
      return;
    }
    steady_matches_ = std::min(steady_matches_ + 1, 16u);
    if (steady_matches_ == 16) {
      const double period = steady_us_ / slots;
      if (Close(display_us, period) || IsReflexSyncPeriod(steady_us_, slots, refresh_)) {
        const bool full_pair_verified = full_pair_verified_;
        const double refresh = refresh_;
        Reset();
        full_pair_verified_ = full_pair_verified;
        refresh_ = refresh;
        refresh_cap_confirmed_ = true;
        return;
      }
      // Once corroborated by the render cadence, variable game work can
      // mask the quantized period without changing the driver limit.
      confirmed_ = true;
      refresh_cap_confirmed_ = false;
      period_us_ = period;
      age_ = 0;
    }
  }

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
  double refresh_ = 0, period_us_ = 0, steady_us_ = 0;
  unsigned age_ = 0, steady_matches_ = 0, steady_slots_ = 0;
  unsigned reflex_sync_matches_ = 0, reflex_sync_slots_ = 0, full_refresh_windows_ = 0;
  bool confirmed_ = false, full_pair_verified_ = false, refresh_cap_confirmed_ = false;
};

struct ThroughputSample {
  double ratio = 0;
  double real_fps = 0;
  double output_fps = 0;
  double work_ms = 0;
  double wait_ms = 0;
};

// Confirms a fixed-refresh non-VRR cap when fractional scheduling sustains
// exact refresh-rate output (>= 0.990 * refresh) under Reflex/VSync wait â€”
// physically impossible on VRR ON where Reflex caps below refresh.
inline bool DriverPacingInterval::ObserveFullRefreshThroughput(
    double refresh, const ThroughputSample& sample, bool reflex_driven) {
  if (refresh_cap_confirmed_) return true;
  if (!reflex_driven || confirmed_ || !std::isfinite(refresh) || refresh < 20.0 ||
      sample.ratio < 2.0 || sample.real_fps <= 0.0 || sample.output_fps <= 0.0) {
    full_refresh_windows_ = 0;
    return false;
  }
  const double period_ms = 1000.0 / sample.real_fps;
  const bool at_full_refresh =
      sample.output_fps >= 0.990 * refresh && sample.output_fps <= 1.015 * refresh;
  const bool ratio_aligned =
      std::abs((sample.output_fps / sample.real_fps) - sample.ratio) <= 0.08;
  const bool wait_paced = sample.wait_ms >= 0.25 * period_ms;
  if (at_full_refresh && ratio_aligned && wait_paced) {
    if (++full_refresh_windows_ >= 3u) {
      const bool full_pair_verified = full_pair_verified_;
      Reset();
      full_pair_verified_ = full_pair_verified;
      refresh_ = refresh;
      refresh_cap_confirmed_ = true;
      return true;
    }
  } else {
    full_refresh_windows_ = 0;
  }
  return false;
}

// An integer Reflex cadence can hold a game below its demonstrated render
// rate. Try its previous render rate when the loss is dominated by waits.
// Let a workload that cannot sustain the lower ratio resume normal control.
class RenderPacingRecovery {
 public:
  void Observe(const ThroughputSample& sample, double target, bool driver_paces) {
    if (sample.real_fps <= 0 || target <= 0) return;
    const double period = 1000.0 / sample.real_fps;
    const bool paced = driver_paces && sample.wait_ms >= .60 * period;
    // A window that meets the output target is a proven operating point even
    // under driver metering. In a fully Reflex-metered title every window reads
    // as paced, so the unpaced reference below stays empty and recovery never
    // learns that the game rendered faster (Tekken: 60 FPS at 2x, then 41-47).
    if (sample.output_fps >= target * .985 && sample.real_fps > demonstrated_.real_fps) demonstrated_ = sample;
    if (trial_fps_ > 0) {
      const bool recovered = sample.real_fps >= .95 * trial_fps_ &&
                             sample.real_fps > 1.04 * trial_start_fps_ &&
                             sample.output_fps >= target * .985;
      if (recovered || ++trial_windows_ >= 4) {
        if (!recovered) failed_fps_ = trial_start_fps_;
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
    const ThroughputSample& bench = demonstrated_.real_fps > reference_.real_fps ? demonstrated_ : reference_;
    // Wait-bound frames have small work by construction; compare work only
    // against what the frame period itself allows.
    const bool previously_faster = bench.real_fps > 1.08 * sample.real_fps &&
                                   sample.work_ms <= std::max(bench.work_ms, .5 * period) + 2;
    // Driver sleep dominating the frame while generating above 2x means the
    // driver, not the GPU, sets the render rate: try fewer generated slots.
    // The first target-reaching sample is itself recorded in demonstrated_.
    // It cannot prove that this wait-bound rate is the highest available.
    // Probe one smaller step even when that sample is our only reference.
    const bool cold_start = !previously_faster && sample.ratio >= 2.15 &&
                            sample.wait_ms >= .75 * period;
    if (!(previously_faster || cold_start)) {
      paced_windows_ = 0;
      return;
    }
    if (++paced_windows_ < 2) return;
    // The current scheduler has a hard lower bound of 2x.
    const double candidate_fps = std::min(
        previously_faster ? bench.real_fps : target / std::max(2.0, sample.ratio - .5),
        target / 2.0);
    if (candidate_fps <= 1.04 * sample.real_fps) {
      paced_windows_ = 0;
      return;
    }
    trial_start_fps_ = sample.real_fps;
    trial_fps_ = candidate_fps;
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

  ThroughputSample reference_, demonstrated_;
  double trial_fps_ = 0, trial_start_fps_ = 0, failed_fps_ = 0;
  unsigned trial_windows_ = 0, paced_windows_ = 0;
};

// Retain a measured target-reaching operating point during driver pacing.
// Recovery previously released its trial limit immediately on success, so
// the next metered cadence could raise the ratio back to its old equilibrium.
// This limit is independent of the transient recovery trial. It is not a
// forced multiplier: a lower ordinary request remains possible.
class ProvenPacingPoint {
 public:
  void Observe(const ThroughputSample& sample, double target, bool driver_paces) {
    if (!(target > 0) || !driver_paces) { Reset(); return; }
    if (std::abs(target - target_) > .5) { Reset(); target_ = target; }
    if (sample.real_fps <= 0 || sample.ratio < 2 || sample.output_fps < sample.real_fps) return;
    const double measured = sample.output_fps / sample.real_fps;
    const bool aligned = std::abs(measured - sample.ratio) <= .12;
    const bool reaches = sample.output_fps >= .985 * target && sample.output_fps <= 1.015 * target;
    const bool waits = sample.wait_ms >= .60 * (1000.0 / sample.real_fps);
    if (aligned && reaches && waits) {
      double candidate = std::max(2.0, target / sample.real_fps);
      if (std::abs(candidate - std::round(candidate)) <= .035) candidate = std::round(candidate);
      if (!limit_ || candidate < limit_ - .035) limit_ = candidate;
    }
    if (!limit_) return;
    // Only judge the retained rate after the actual request has settled
    // near it. Brief pacing changes and unsettled transitions are not proof
    // of insufficient GPU throughput. A sustained output shortfall releases
    // the limit even if the native driver continues to impose waits.
    const bool at_limit = std::abs(sample.ratio - limit_) <= .10;
    if (at_limit && sample.output_fps < .985 * target) {
      if (++short_windows_ >= 8) { limit_ = 0; short_windows_ = 0; }
    } else {
      short_windows_ = 0;
    }
  }
  double Limit(double desired, double target) const {
    return limit_ > 0 && std::abs(target - target_) <= .5 ? std::min(desired, limit_) : desired;
  }
  double Held() const { return limit_; }
  void Reset() { *this = {}; }
 private:
  double target_ = 0, limit_ = 0;
  unsigned short_windows_ = 0;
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
      } else if (std::abs(sample.ratio - ceiling_) <= .06) {
        // A previous throughput loss is not a permanent hardware limit.
        // Retry only after valid windows at the backed-off operating point.
        // If the trial fails, keep the original loss guard and increase the
        // cooldown. This avoids rapid cycling on a truly saturated workload.
        const unsigned retry_after = 12u << retry_level_;
        if (++retry_windows_ >= retry_after) {
          const unsigned next_level = std::min(retry_level_ + 1, 3u);
          Reset();
          retry_level_ = next_level;
          reference_ = sample;
        }
      } else {
        retry_windows_ = 0;
      }
      return;
    }
    if (sample.output_fps >= target * .985) retry_level_ = 0;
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
        retry_windows_ = 0;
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
  unsigned retry_windows_ = 0, retry_level_ = 0;
};
}  // namespace hsf::fractional
