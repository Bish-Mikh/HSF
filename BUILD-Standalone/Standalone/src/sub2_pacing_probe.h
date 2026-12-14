#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>

namespace hsf::fractional {

// A driver-paced 2x can mask render headroom. Briefly reduce generation and
// retain the lower ratio only when completed submissions support it.
class Sub2PacingProbe {
 public:
  void Select(double target, double paced_ratio, double desired, bool eligible, double now_ms) {
    if (target_ > 0 && std::abs(target - target_) > .015 * target_) Reset();
    if (ceiling_ > 0 && !eligible) {
      ceiling_ = 0;
      exploring_ = false;
    }
    if (!eligible) return;
    if (ceiling_ > 0 && now_ms - last_sample_ms_ > 2800) {
      Backoff(now_ms);
      return;
    }
    if (ceiling_ > 0) {
      target_ = target;
    } else if (now_ms >= retry_at_ms_ && paced_ratio >= 1.985 && paced_ratio <= 2.0 &&
               std::abs(desired - 2.0) <= .035) {
      target_ = target;
      ceiling_ = 1.90;
      last_sample_ms_ = now_ms;
      exploring_ = true;
    }
  }

  void Observe(double real_fps, double submitted_fps, double now_ms) {
    if (!Active() || real_fps <= 0) return;
    last_sample_ms_ = now_ms;
    const double required = target_ / real_fps;
    if (submitted_fps < .985 * target_) {
      exploring_ = false;
      if (required < 1.985) {
        ceiling_ = std::max(1.0, required);
        failures_ = 0;
      } else {
        Backoff(now_ms);
      }
    } else if (exploring_ && ceiling_ > 1.0) {
      failures_ = 0;
      ceiling_ = std::max(1.0, std::min(ceiling_, required) - .10);
    }
  }

  double Limit(double desired) const { return Active() ? std::min(desired, ceiling_) : desired; }
  bool Active() const { return ceiling_ > 0; }
  void Reset() { *this = {}; }

 private:
  void Backoff(double now_ms) {
    ceiling_ = 0;
    exploring_ = false;
    last_sample_ms_ = 0;
    const uint32_t step = std::min<uint32_t>(failures_, 3u);
    static constexpr double kBackoffMs[4] = {5000.0, 15000.0, 45000.0, 120000.0};
    retry_at_ms_ = now_ms + kBackoffMs[step];
    if (failures_ < 3u) ++failures_;
  }

  double ceiling_ = 0;
  double target_ = 0;
  double retry_at_ms_ = 0;
  double last_sample_ms_ = 0;
  uint32_t failures_ = 0;
  bool exploring_ = false;
};

}  // namespace hsf::fractional
