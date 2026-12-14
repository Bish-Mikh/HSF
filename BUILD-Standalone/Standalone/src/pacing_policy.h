#pragma once
#include <algorithm>
#include <cmath>
#include <cstdint>

namespace hsf::fractional {

// When our inferred cap changes the game's native Reflex option, that
// timing is no longer independent evidence for another inferred cap.
inline bool InferredReflexCapApplied(uint32_t requested,uint32_t applied,uint32_t cap,bool inferred) {
  return inferred && cap && requested && applied>requested && applied==1000000u/cap;
}

// A cap inferred within the rounding error of our own output target is
// ambiguous. An independently observed lower cap is still authoritative.
class InferredDriverCap {
 public:
  void Observe(double candidate, uint32_t density) {
    const auto next=static_cast<uint32_t>(candidate);
    if (value_!=next) {value_=next; observed_density_=density;}
  }
  bool RaiseDensity(uint32_t previous, uint32_t requested) {
    if (!value_ || !previous || requested<=previous || requested<=value_ ||
        std::abs(double(previous)-value_)>1. ||
        std::abs(double(observed_density_)-value_)>1.) return false;
    Reset();
    return true;
  }
  uint32_t Value() const { return value_; }
  void Reset() { *this={}; }
 private:
  uint32_t value_=0, observed_density_=0;
};

// Publish an integer only when the Dynamic request and the actual submitted
// frame counts agree. Fractional verification uses its existing path.
inline unsigned ExactSubmittedInteger(uint64_t real, uint64_t generated, float requested) {
  if (!real || !generated || generated%real || !std::isfinite(requested)) return 0;
  const auto extra=generated/real;
  if (extra>5 || std::abs(requested-static_cast<float>(extra+1))>.005f) return 0;
  return static_cast<unsigned>(extra+1);
}

// The target may change while a paired vendor carrier stays the same.
// Compare throughput to the *current* density, not the previous absolute FPS.
class ReflexCadenceTrial {
 public:
  enum class Event { none, started, retained, restored };
  uint32_t PeriodUs() const { return period_us_; }
  bool Active() const { return period_us_!=0; }
  uint32_t RetainedPeriodUs() const { return retained_ ? period_us_ : 0; }
  void Reset() { *this={}; }

  // Reusing a previous period is allowed only after fresh paired throughput.
  bool Resume(float target,float base,uint32_t period,int32_t baseline_us) {
    if (Active() || !period || !std::isfinite(target) || !std::isfinite(base) ||
        base<=0 || std::abs(target/base-2.f)>=.015f || baseline_us<=0) return false;
    Reset();
    target_=target;
    base_before_=base;
    period_us_=period;
    baseline_us_=baseline_us;
    paired_=true;
    return true;
  }

  Event Observe(float target, float base, float output, int32_t pipeline_us, int32_t game_us) {
    if (!std::isfinite(target) || !std::isfinite(base) || !std::isfinite(output) ||
        target<=0 || base<=0 || output<base || pipeline_us<=0) return Event::none;
    if (std::abs(target-target_)>.5f) {
      const bool pending=Active() && !retained_;
      if (!retained_) Reset();
      target_=target;
      good_=bad_=0;
      if (pending) return Event::restored;
      if (retained_) {
        paired_=paired_ && std::abs(target/base_before_-2.f)<.015f;
        return Event::none;
      }
    }
    if (period_us_) {
      const bool delivered=base>=(paired_ ? .997f : .98f)*base_before_ &&
                           output>=(paired_ ? .995f : .97f)*target;
      bad_=delivered ? 0 : bad_+1;
      if (bad_>=2) { period_us_=0; retained_=false; rejected_=true; return Event::restored; }
      if (retained_) return Event::none;
      if (!delivered) { good_=0; return Event::none; }
      if (++good_<2) return Event::none;
      const bool latency=pipeline_us+1000<baseline_us_;
      const bool phase_ready=!paired_ || game_us<.30f*period_us_;
      if (latency && phase_ready) { retained_=true; return Event::retained; }
      // Allow the native sleep phase to advance across one real interval
      // while fresh measured delivery remains at the original target.
      if (good_<(paired_ ? 12u : 5u)) return Event::none;
      period_us_=0; rejected_=true; return Event::restored;
    }
    if (rejected_) return Event::none;
    const bool stable=std::abs(output/target-1.f)<.025f &&
                      game_us>.60f*1000000.f/base;
    if (!stable) { good_=0; return Event::none; }
    if (++good_<2) return Event::none;
    base_before_=base;
    baseline_us_=pipeline_us;
    paired_=std::abs(output/base-2.f)<.015f && std::abs(target/base-2.f)<.015f;
    const double real_period=1000000./base;
    // At exact cadence the game's wait and Reflex sleep can lock at the
    // wrong relative phase. A small native period margin makes that phase
    // advance while retaining the normal Dynamic output target.
    period_us_=static_cast<uint32_t>(paired_
        ? std::ceil(std::max(real_period,2000000./target*1.0012)) : std::round(real_period));
    good_=bad_=0;
    return Event::started;
  }
  int32_t BaselineUs() const { return baseline_us_; }
 private:
  float target_=0, base_before_=0;
  uint32_t period_us_=0;
  int32_t baseline_us_=0;
  unsigned good_=0, bad_=0;
  bool retained_=false, rejected_=false, paired_=false;
};
// A short recovery opportunity based on a stable FG-off observation. Never
// treat a wait-bound 3x/4x equilibrium as proof that the app cannot run faster.
class StartupPairGuard {
 public:
  static bool Eligible(double target,double base) {
    return std::isfinite(target) && std::isfinite(base) && base>0 &&
           target>base && target<=2.05*base;
  }
  void Begin(double target,double base,double now) {
    Reset();
    if (Eligible(target,base)) { target_=target; base_=base; deadline_=now+5000.; }
  }
  double Limit(double desired,double target,double now,bool metered,double real,double work,double wait) {
    if (!deadline_ || !metered || now>=deadline_ || std::abs(target-target_)>1.0) return desired;
    // If a real sample indicates genuine workload pressure, release rather
    // than artificially hold a two-slot ratio. No extra software sleep.
    if (real>0 && real<.95*base_ && (wait<.60*(1000./real) || work>.75*(1000./base_))) {
      Reset(); return desired;
    }
    return std::min(desired,2.0);
  }
  void Reset() { *this={}; }
 private:
  double target_=0,base_=0,deadline_=0;
};
} // namespace hsf::fractional

