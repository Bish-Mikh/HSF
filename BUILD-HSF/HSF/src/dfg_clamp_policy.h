#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>

namespace hsf::fractional {

// Short measured real-frame interval window used when DfgClamp releases
// driver cadence locking across workload transitions.
class RecentCadence {
 public:
  void Observe(double gap_ms) {
    sum_ -= samples_[next_];
    samples_[next_] = gap_ms;
    sum_ += gap_ms;
    next_ = (next_ + 1) % samples_.size();
    count_ = std::min(samples_.size(), count_ + 1);
  }

  bool Ready() const { return count_ == samples_.size(); }
  double Period() const { return count_ ? sum_ / static_cast<double>(count_) : 0.0; }
  void Reset() { *this = {}; }

 private:
  std::array<double, 4> samples_{};
  size_t next_ = 0, count_ = 0;
  double sum_ = 0.0;
};

// Preserves the confirmed native driver cap across compatible focus and FG
// transitions while invalidating on genuine display, refresh, or Reflex changes.
class RetainedDriverCap {
 public:
  void Save(uintptr_t monitor, double refresh, uint32_t reflex_mode,
            uint32_t reflex_limit_us, bool reflex_known, double cap_fps,
            uint32_t observed_density, bool below_refresh = true) {
    if (!monitor || !std::isfinite(refresh) || refresh < 20.0 ||
        !std::isfinite(cap_fps) || cap_fps < 1.0 || cap_fps > refresh) return;
    monitor_ = monitor;
    refresh_ = refresh;
    reflex_mode_ = reflex_mode;
    reflex_limit_us_ = reflex_limit_us;
    reflex_known_ = reflex_known;
    cap_fps_ = cap_fps;
    observed_density_ = observed_density;
    below_refresh_ = below_refresh;
    valid_ = true;
  }

  bool InvalidatedByDisplay(uintptr_t monitor, double refresh) const {
    if (!valid_) return false;
    if (monitor && monitor != monitor_) return true;
    if (std::isfinite(refresh) && refresh >= 20.0 && std::abs(refresh - refresh_) > 0.5) return true;
    return false;
  }

  bool MatchesReflex(uint32_t reflex_mode, uint32_t reflex_limit_us, bool reflex_known) const {
    if (!valid_) return false;
    if (reflex_known != reflex_known_) return false;
    if (!reflex_known_) return true;
    if (reflex_mode != reflex_mode_) return false;
    if (reflex_limit_us == reflex_limit_us_) return true;
    return NonConstrainingLimit(reflex_limit_us_, cap_fps_, below_refresh_) &&
           NonConstrainingLimit(reflex_limit_us, cap_fps_, below_refresh_);
  }

  bool Matches(uintptr_t monitor, double refresh, uint32_t reflex_mode,
               uint32_t reflex_limit_us, bool reflex_known) const {
    if (!valid_ || !monitor || monitor != monitor_) return false;
    if (!std::isfinite(refresh) || std::abs(refresh - refresh_) > 0.5) return false;
    if (!MatchesReflex(reflex_mode, reflex_limit_us, reflex_known)) return false;
    return cap_fps_ >= 1.0 && cap_fps_ <= refresh;
  }

  bool Valid() const { return valid_; }
  double CapFps() const { return cap_fps_; }
  uint32_t ObservedDensity() const { return observed_density_; }
  bool BelowRefresh() const { return below_refresh_; }
  void Reset() { *this = {}; }

 private:
  static bool NonConstrainingLimit(uint32_t limit_us, double cap_fps, bool below_refresh) {
    if (limit_us == 0) return true;
    if (!std::isfinite(cap_fps) || cap_fps < 1.0) return false;
    const double cap_period_us = 1000000.0 / cap_fps;
    const double threshold_us = below_refresh ? (cap_period_us * 0.995) : (cap_period_us + 2.0);
    return static_cast<double>(limit_us) <= threshold_us;
  }

  uintptr_t monitor_ = 0;
  double refresh_ = 0.0;
  double cap_fps_ = 0.0;
  uint32_t reflex_mode_ = 0;
  uint32_t reflex_limit_us_ = 0;
  uint32_t observed_density_ = 0;
  bool reflex_known_ = false;
  bool below_refresh_ = true;
  bool valid_ = false;
};

// Checks whether native_us matches nvwgf2umx.dll's ReflexSync fixed-refresh
// pacing target: slots * floor(1e6 / refresh) + AdjustUs ([-1000, 0] us idle).
inline bool IsReflexSyncPeriod(double native_us, unsigned slots, double refresh) {
  if (slots < 2 || slots > 6 || !std::isfinite(refresh) || refresh < 20.0 ||
      !std::isfinite(native_us) || native_us <= 0.0) {
    return false;
  }
  const double display_us = 1000000.0 / refresh;
  const double floor_nominal_us = static_cast<double>(slots) * std::floor(display_us);
  const double exact_nominal_us = static_cast<double>(slots) * display_us;
  return native_us >= floor_nominal_us - 1050.0 && native_us <= exact_nominal_us + 75.0;
}

// Under fixed-refresh ReflexSync, native_period_us may sit up to 1 ms below
// slots * display_us while actual real-frame cadence stays locked to slots * display_ms
// (or up to ~1.05 ms below when measured directly at ReflexSleep source_ms).
inline bool IsReflexSyncCadenceAligned(double cadence_ms, unsigned slots, double refresh) {
  if (slots < 2 || slots > 6 || !std::isfinite(refresh) || refresh < 20.0 ||
      !std::isfinite(cadence_ms) || cadence_ms <= 0.0) {
    return false;
  }
  const double expected_ms = static_cast<double>(slots) * (1000.0 / refresh);
  return cadence_ms >= expected_ms - 1.15 && cadence_ms <= expected_ms + 0.35;
}

// Extracts actual presentation-queue backpressure in microseconds from Reflex
// report timestamps without double-counting pure CPU render submission work.
inline uint64_t ComputePresentQueueUs(uint64_t sim_end, uint64_t submit_start,
                                      uint64_t submit_end, uint64_t present_start,
                                      uint64_t present_end) {
  if (sim_end == 0 || present_end <= sim_end) return 0;
  uint64_t pure_submit_us = 0;
  if (submit_start > 0 && submit_end > submit_start) {
    const uint64_t present_bound =
        (present_start > sim_end && present_start < present_end) ? present_start : present_end;
    if (submit_start < present_bound && submit_end > sim_end) {
      const uint64_t s0 = std::max(submit_start, sim_end);
      const uint64_t s1 = std::min(submit_end, present_bound);
      if (s1 > s0) pure_submit_us = s1 - s0;
    }
  }
  const uint64_t raw_span_us = present_end - sim_end;
  return raw_span_us > pure_submit_us ? (raw_span_us - pure_submit_us) : 0;
}

// Closed-loop continuous + queue-feedback pacer active only on confirmed
// fixed-refresh non-VRR displays while DfgClamp is engaged.
class FixedRefreshQueuePacer {
 public:
  struct Output {
    bool active = false;       // true whenever continuous non-VRR pacing is supplying limit_us
    bool draining = false;     // true ONLY while excess queue drainage (AdjustUs > 0) is active
    uint32_t limit_us = 0;     // continuous real-frame Reflex limit (round(pace_ratio * vblank + adjust))
    double held_ratio = 0.0;   // upward-freeze ceiling during draining (0 when not draining)
    bool engaged_now = false;  // draining transitioned false -> true
    bool released_now = false; // draining transitioned true -> false
  };

  Output Observe(bool eligible_non_vrr, double refresh, double current_ratio, double queue_us) {
    Output out{};
    if (!eligible_non_vrr || !std::isfinite(refresh) || refresh < 20.0 ||
        !std::isfinite(current_ratio) || current_ratio < 1.0 ||
        !std::isfinite(queue_us) || queue_us < 0.0) {
      out.released_now = draining_;
      Reset();
      return out;
    }
    const double vblank_us = 1000000.0 / refresh;
    const double target_us = std::max(5000.0, 1.0 * vblank_us);
    const double engage_us = std::max(10000.0, 2.0 * vblank_us);
    const double severe_us = std::max(24000.0, 4.0 * vblank_us);
    const double max_adjust_us = std::min(10000.0, 1.5 * vblank_us);
    const double clamped_ratio = std::clamp(current_ratio, 1.0, 6.0);

    if (!draining_) {
      if (queue_us >= severe_us) {
        draining_ = true;
        held_ratio_ = clamped_ratio;
        high_samples_ = 0;
        out.engaged_now = true;
      } else if (queue_us > engage_us) {
        if (++high_samples_ >= 2) {
          draining_ = true;
          held_ratio_ = clamped_ratio;
          high_samples_ = 0;
          out.engaged_now = true;
        }
      } else {
        high_samples_ = 0;
      }
    } else if (queue_us <= target_us) {
      draining_ = false;
      held_ratio_ = 0.0;
      high_samples_ = 0;
      out.released_now = true;
    } else if (clamped_ratio < held_ratio_) {
      // Allow genuine downward ratio changes while freezing upward sleep inflation.
      held_ratio_ = clamped_ratio;
    }

    const double pace_ratio = draining_ ? held_ratio_ : clamped_ratio;
    const double adjust_us =
        draining_ ? std::clamp(std::max(0.0, queue_us - target_us) / 5.0, 0.0, max_adjust_us) : 0.0;
    const uint32_t raw_limit = static_cast<uint32_t>(
        std::ceil(pace_ratio * vblank_us + adjust_us - 1e-6));
    if (limit_us_ == 0 || out.engaged_now || out.released_now ||
        std::abs(static_cast<int64_t>(raw_limit) - static_cast<int64_t>(limit_us_)) >= 200) {
      limit_us_ = raw_limit;
    }
    active_ = true;
    out.active = true;
    out.draining = draining_;
    out.limit_us = limit_us_;
    out.held_ratio = held_ratio_;
    return out;
  }

  bool Active() const { return active_; }
  bool Draining() const { return draining_; }
  uint32_t LimitUs() const { return limit_us_; }
  double HeldRatio() const { return held_ratio_; }
  void Reset() { *this = {}; }

 private:
  bool active_ = false;
  bool draining_ = false;
  uint32_t limit_us_ = 0;
  double held_ratio_ = 0.0;
  uint32_t high_samples_ = 0;
};

// Computes unblocked real-frame demand when Reflex sleep or fixed-refresh VSync
// backpressure stretches cadence above actual GPU/CPU work, preventing VSync traps.
inline double UnblockedWorkDesired(double current_desired, double effective_period_ms,
                                   double target_fps, double work_period_ms,
                                   double reflex_sleep_ms, double queue_ms,
                                   double engage_queue_ms, bool draining) {
  if (!(current_desired > 0.0 && effective_period_ms > 0.0 && target_fps > 0.0 &&
        work_period_ms > 0.0 && std::isfinite(work_period_ms))) {
    return current_desired;
  }
  const bool paced_or_blocked = draining || reflex_sleep_ms >= 1.5 || queue_ms > engage_queue_ms;
  if (!paced_or_blocked) return current_desired;
  const double padded_work_ms = work_period_ms * 1.04;
  if (padded_work_ms >= effective_period_ms) return current_desired;
  const double work_desired = target_fps * padded_work_ms / 1000.0;
  return std::min(current_desired, work_desired);
}

// Verifies a synchronous group-aligned window that landed on an integer multiplier
// (200..600) so v3 (Base FPS + integer multiplier) publishes without dead-zone gaps.
inline uint32_t VerifiedSyncIntegerHundredths(bool active, bool window_valid, uint32_t real,
                                              uint32_t generated, uint32_t extra_completed,
                                              uint32_t extra_reported, float requested_ratio) {
  if (!active || !window_valid || !real || extra_completed > 1 || extra_reported > 1 ||
      !std::isfinite(requested_ratio)) {
    return 0;
  }
  const uint32_t hundredths = 100u + (100u * generated + real / 2u) / real;
  if (hundredths < 200u || hundredths > 600u || (hundredths % 100u) != 0u) return 0;
  const float integer = static_cast<float>(hundredths / 100u);
  if (std::abs(requested_ratio - integer) > 0.08f) return 0;
  return hundredths;
}

// Tracks whether an unconfirmed Dynamic MFG probe is actually experiencing a
// quantized driver pacing lock (vs running freely in an unquantized band).
// Prevents premature cap=0 fallback in unquantized scenes while guaranteeing
// DfgClamp still engages if an unusual display/driver locks without matching
// standard cap confirmation.
class DfgClampProbeTracker {
 public:
  enum class Decision { probing, confirmed_vrr, confirmed_refresh, fallback_lock };

  Decision Observe(bool confirmed_vrr, bool confirmed_refresh, double refresh,
                   uint64_t native_period_us, unsigned native_slots,
                   double recent_period_ms, bool recent_ready,
                   bool wait_bound_or_recovery) {
    if (confirmed_vrr) return Decision::confirmed_vrr;
    if (confirmed_refresh) return Decision::confirmed_refresh;
    ++probe_frames_;

    bool locked_sample = false;
    if (native_slots >= 2 && std::isfinite(refresh) && refresh >= 20.0 &&
        native_period_us > 0 && recent_ready && recent_period_ms > 0.0) {
      const double display_us = 1000000.0 / refresh;
      const double sample_us = static_cast<double>(native_period_us) / static_cast<double>(native_slots);
      const bool in_pacing_band =
          (sample_us >= 0.995 * display_us && sample_us <= 1.10 * display_us) ||
          IsReflexSyncPeriod(static_cast<double>(native_period_us), native_slots, refresh);
      const bool cadence_aligned =
          std::abs(static_cast<double>(native_period_us) / 1000.0 - recent_period_ms) < 0.50;
      const bool timer_steady = prev_slots_ == native_slots && prev_period_us_ > 0 &&
          std::abs(static_cast<double>(native_period_us) - static_cast<double>(prev_period_us_)) <= 35.0;
      locked_sample = in_pacing_band && cadence_aligned && timer_steady && wait_bound_or_recovery;
    }
    prev_period_us_ = native_period_us;
    prev_slots_ = native_slots;

    if (locked_sample) {
      ++locked_frames_;
    } else if (locked_frames_ > 0) {
      --locked_frames_;
    }
    if (probe_frames_ >= 90 && locked_frames_ >= 60) {
      return Decision::fallback_lock;
    }
    return Decision::probing;
  }

  uint32_t ProbeFrames() const { return probe_frames_; }
  uint32_t LockedFrames() const { return locked_frames_; }
  void Reset() { *this = {}; }

 private:
  uint64_t prev_period_us_ = 0;
  unsigned prev_slots_ = 0;
  uint32_t probe_frames_ = 0;
  uint32_t locked_frames_ = 0;
};

// True only when DfgClamp is engaged and the driver's selector confirms
// maxMultiplier=1 took effect (zero stock generated frames), so integer
// DfgBasicMode pacing locks cannot occur.
inline bool DfgClampHonored(bool clamp_engaged, uint32_t stock_count) {
  return clamp_engaged && stock_count == 0;
}

// Slew multiplier toward target using measured cadence so output neither
// overshoots on sudden GPU speedups nor stalls on sudden slowdowns.
inline double StepClampedRatio(double current_ratio, double bounded, double minimum,
                               double ceiling, bool retained, bool clamp_active,
                               bool steady, double target, double recent_period_ms) {
  if (current_ratio == 0.0 || (bounded < 2.0 && current_ratio >= 2.0) ||
      (retained && current_ratio > 2.0)) {
    return std::clamp(bounded, minimum, ceiling);
  }
  double next = current_ratio + std::clamp(bounded - current_ratio, -0.025, 0.025);
  if (clamp_active && target > 0.0 && std::isfinite(recent_period_ms) && recent_period_ms > 0.0) {
    const double instant_ratio = target * recent_period_ms / 1000.0;
    if (bounded < current_ratio) {
      next = std::min(next, std::max(bounded, instant_ratio));
    } else if (!steady && bounded > current_ratio) {
      next = std::max(next, std::min(bounded, instant_ratio));
    }
  }
  return std::clamp(next, minimum, ceiling);
}

struct ResolvedReflexOptions {
  uint32_t mode = 0;
  uint32_t frame_limit_us = 0;
  bool indirect_override = false;
};

inline uint32_t CeilRefreshPeriodUs(double refresh_hz) {
  if (!std::isfinite(refresh_hz) || refresh_hz < 20.0 || refresh_hz > 1000.0) return 0u;
  return static_cast<uint32_t>(std::ceil((1000000.0 / refresh_hz) - 1e-6));
}

inline ResolvedReflexOptions ResolveReflexOptions(
    bool indirect_display, double monitor_refresh_hz, uint32_t game_mode,
    uint32_t game_limit_us, uint32_t effective_cap, uint32_t cadence_limit_us,
    uint32_t queue_limit_us, bool non_vrr_clamp) {
  ResolvedReflexOptions out{};
  out.mode = game_mode;
  uint32_t period = game_limit_us;
  if (cadence_limit_us) {
    period = std::max(period, cadence_limit_us);
  } else if (effective_cap) {
    const uint32_t cap_us = indirect_display
        ? CeilRefreshPeriodUs(static_cast<double>(effective_cap))
        : (1000000u / effective_cap);
    if (game_limit_us) period = std::max(period, cap_us);
    else if (non_vrr_clamp || indirect_display) period = cap_us;
  }
  if (indirect_display) {
    if (out.mode == 0u) {
      out.mode = 1u;  // sl::ReflexMode::eLowLatency
      out.indirect_override = true;
    }
    const uint32_t refresh_us = CeilRefreshPeriodUs(monitor_refresh_hz);
    if (refresh_us > period) {
      period = refresh_us;
      out.indirect_override = true;
    }
  }
  if (queue_limit_us) period = std::max(period, queue_limit_us);
  out.frame_limit_us = period;
  return out;
}

// Returns the actual multiplier being delivered on this present so
// FixedRefreshQueuePacer never paces for a stale 2x..6x ratio when OnSelect
// skipped generation (output[0] == 0 -> 1.0x real-only delivery).
inline double ActivePacerRatio(bool generated_scheduled, double scheduled_ratio,
                               uint32_t delivered_slots) {
  if (generated_scheduled && std::isfinite(scheduled_ratio) && scheduled_ratio >= 1.0) {
    return std::clamp(scheduled_ratio, 1.0, 6.0);
  }
  if (delivered_slots >= 2u) {
    return std::clamp(static_cast<double>(delivered_slots), 1.0, 6.0);
  }
  return 1.0;
}

// True only on foreground indirect displays when HSF upgraded game Reflex
// mode 0 -> 1 and the game itself is not calling slReflexSleep, eliminating
// the ~1-frame GameThread-ahead latency gap during FG OFF without double-sleeping.
inline bool ShouldRunIndirectFallbackSleep(bool indirect_display, bool foreground,
                                           bool indirect_reflex_active,
                                           uint32_t game_reflex_mode,
                                           uint64_t now_tick_ms,
                                           uint64_t last_native_sleep_tick_ms) {
  if (!indirect_display || !foreground || !indirect_reflex_active || game_reflex_mode != 0u) {
    return false;
  }
  if (last_native_sleep_tick_ms == 0u) return true;
  return now_tick_ms >= last_native_sleep_tick_ms &&
         (now_tick_ms - last_native_sleep_tick_ms) >= 250u;
}

// Prevent unblocked-work estimation (which includes synthetic game wait in
// ReShade's sl_bring simulation span) from dragging a >=1.92x ratio below
// 2.0x while Sub-2x is not active, which would otherwise trigger false 1x
// dropouts under DfgClamp. Genuine >2x traps still release down to 2.0x.
inline double ClampUnblockedDesiredForActiveBand(double current_desired,
                                                 double unblocked_desired,
                                                 bool allow_sub2) {
  if (!allow_sub2 && current_desired >= 1.92) {
    return std::min(current_desired, std::max(unblocked_desired, 2.0));
  }
  return unblocked_desired;
}

// Under DfgClamp (output[0]==0), returning early on !stable for desired in
// [1.92, 2.00) leaves FG off (1x) and slams FixedRefreshQueuePacer to 1x.
// Preserve Sub-2x warmup deferral for desired < 1.92 (or non-clamped runs).
inline bool ShouldDeferUnstableSub2(bool sub2_available, bool stable, bool retained,
                                    bool clamp_was_active, double desired) {
  return sub2_available && !stable && !retained && desired > 1.0 && desired < 2.0 &&
         (!clamp_was_active || desired < 1.92);
}

// Under DfgClamp, asynchronous native presentation is decoupled from the
// legacy 2x ReflexCadenceTrial and may be used across the full fractional
// range (1..6x) whenever synchronous presentation drops generated frames.
inline bool AllowAsyncPresentationRatio(bool dfg_clamp_ready, float requested_ratio) {
  return requested_ratio > 1.0f && requested_ratio <= (dfg_clamp_ready ? 6.0f : 2.12f);
}


// Hysteresis-based integer boundary snap around 2.00x to avoid the 1/1
// off-midpoint phase quality cliff (~8.45 dB drop when phase drifts slightly
// off 0.50) without imposing a 2.0x floor or blocking genuine Sub-2X workloads.
inline double SnapIntegerBoundary(double ratio, double previous_ratio, double minimum, double ceiling) {
  for (int n = 2; n <= 6; ++n) {
    const double target_n = static_cast<double>(n);
    if (minimum > target_n || ceiling < target_n) continue;
    const bool was_snapped = std::abs(previous_ratio - target_n) < 1e-6;
    const double low = was_snapped ? (target_n - 0.30) : (target_n - 0.24);
    const double high = was_snapped ? (target_n + 0.05) : (target_n + 0.03);
    if (ratio >= low && ratio <= high) return target_n;
  }
  return ratio;
}
// Smart VRR Follower: on VRR displays, keeps DLSS-G on pure integer multipliers
// (2x..6x) riding VRR instead of forcing stuttery fractional multipliers or
// throttling real FPS down to fit a higher integer.
class VrrIntegerFollower {
 public:
  // Dynamic VRR Integer + Smart Snapping policy (ratio = vrr_target_out / uncapped_real_fps):
  // On 144 Hz (vrr_target_out = 138.24 Hz):
  //   1x <-> 2x: 2x->1x at <= 1.49 (>= 92.8 real, 1.5s), 1x->2x at >= 1.60 (<= 86.4 real, 1.2s)
  //   2x <-> 3x: 2x->3x at >= 2.42 (<= 57.1 real, 1.0s), 3x->2x at <= 2.30 (>= 60.1 real, 1.0s)
  //   3x <-> 4x: 3x->4x at >= 3.48 (<= 39.7 real, 1.0s), 4x->3x at <= 3.30 (>= 41.9 real, 1.0s)
  double Select(bool eligible_vrr, double raw_ratio, double /*minimum*/, double ceiling,
                double now_ms) {
    if (!eligible_vrr || !std::isfinite(raw_ratio) || !std::isfinite(ceiling) ||
        ceiling < 2.0) {
      Reset();
      return raw_ratio;
    }
    const int max_n = std::clamp(static_cast<int>(std::floor(ceiling + 1e-6)), 2, 6);

    if (latched_n_ < 1 || latched_n_ > max_n) {
      // Never cold-latch straight into 3x/4x on a scene-load hitch: start at 1x if clearly light, else 2x.
      latched_n_ = (raw_ratio <= 1.49) ? 1 : 2;
      pending_n_ = 0;
      pending_since_ms_ = 0.0;
      return static_cast<double>(latched_n_);
    }

    auto up_threshold = [](int n) -> double {
      if (n == 1) return 1.31;   // 1x -> 2x below ~105.5 FPS on 144 Hz (OLED motion clarity sweet spot)
      return static_cast<double>(n) + 0.75;  // Step up to (n+1)x around 50 real FPS on 144Hz (ratio >= 2.75)
    };
    auto down_threshold = [](int n) -> double {
      if (n == 2) return 1.21;   // 2x -> 1x above ~114.2 FPS on 144 Hz (diminishing returns cutoff)
      return static_cast<double>(n) - 0.45;  // Step down to (n-1)x around 54 real FPS on 144Hz (ratio <= 2.55)
    };

    int desired_n = latched_n_;
    while (desired_n < max_n && raw_ratio >= up_threshold(desired_n)) {
      ++desired_n;
    }
    while (desired_n > 1 && raw_ratio <= down_threshold(desired_n)) {
      --desired_n;
    }

    if (desired_n == latched_n_) {
      pending_n_ = 0;
      pending_since_ms_ = 0.0;
      return static_cast<double>(latched_n_);
    }

    double hold_ms = 1500.0;
    if (desired_n < latched_n_) {
      if (latched_n_ == 2 && desired_n == 1) {
        hold_ms = 1500.0;
      } else if ((latched_n_ - desired_n) >= 2) {
        hold_ms = 400.0;   // Fast recovery when a low-FPS cutscene ends and gameplay resumes
      } else {
        hold_ms = 3000.0;  // Avoid VRR ping-pong on single-step downs (3x->2x, 4x->3x, 5x->4x, 6x->5x); Reflex caps VRR cleanly
      }
    } else {
      // Stepping up: require 1.5s sustained drop so Alt-Tab/Refocus and scene-cut hitches
      // never jump straight from 2x to 4x.
      hold_ms = 1500.0;
    }

    if (pending_n_ != desired_n || pending_since_ms_ <= 0.0 || now_ms < pending_since_ms_) {
      pending_n_ = desired_n;
      pending_since_ms_ = now_ms;
    } else if ((now_ms - pending_since_ms_) >= hold_ms) {
      latched_n_ = desired_n;
      pending_n_ = 0;
      pending_since_ms_ = 0.0;
    }
    return static_cast<double>(latched_n_);
  }

  int Latched() const { return latched_n_; }
  void Reset() {
    latched_n_ = 0;
    pending_n_ = 0;
    pending_since_ms_ = 0.0;
  }

 private:
  int latched_n_ = 0;
  int pending_n_ = 0;
  double pending_since_ms_ = 0.0;
};
}  // namespace hsf::fractional

