#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>

namespace hsf::fractional {

// Use two adjacent groups of actual app presents to establish a reference.
// Present and Reflex waits can extend the period without adding render work.
class Sub2Activation {
 public:
  void Observe(double gap, double sync) {
    const auto midpoint=(next_+gaps_.size()/2)%gaps_.size();
    older_+=gaps_[midpoint]-gaps_[next_];
    recent_+=gap-gaps_[midpoint];
    const auto wait=std::clamp(sync,0.,gap);
    wait_+=wait-waits_[next_];
    gaps_[next_]=gap;
    waits_[next_]=wait;
    next_=(next_+1)%gaps_.size();
    samples_=std::min(samples_+1,gaps_.size());
    ++serial_;
    if (transition_) --transition_;
    if (Ready() && std::abs(recent_-older_)<=.12*std::min(recent_,older_)) {
      const auto period=Period();
      if (!reference_ || (!transition_ && serial_-reference_at_>2*gaps_.size()) || period<reference_) {
        reference_=period;
      }
      if (period<=1.01*reference_) reference_at_=serial_;
    }
  }

  bool Ready() const { return samples_==gaps_.size(); }
  double Period() const { return Ready() ? (older_+recent_)/gaps_.size() : 0.; }
  double Reference() const { return reference_; }

  double Desired(double target, bool metered) const {
    const auto period=Period();
    const bool reference_valid=reference_ && serial_-reference_at_<=2*gaps_.size();
    const bool wait_bound=wait_>=.60*(older_+recent_) &&
                           period-wait_/gaps_.size()<=.75*reference_;
    if (Ready() && metered && reference_valid && transition_ && wait_bound &&
        target*reference_/1000. < 1.98 && target*period/1000.>=2.) return target*reference_/1000.;
    return target*period/1000.;
  }

  bool Update(double desired, double target) {
    if (!Ready()) return false;
    if (evaluated_==serial_) return active_;
    evaluated_=serial_;
    const double slower_half=2.*std::max(older_,recent_)/gaps_.size();
    const bool below_pair=desired>1. && desired<1.995 &&
                          (target*slower_half/1000.<1.995 || (transition_ && desired<1.98));
    if (below_pair) { active_=true; outside_=0; }
    else if (active_ && (desired>=1.995 || desired<=1.)) {
      if (++outside_>=gaps_.size()) { active_=false; outside_=0; }
    } else outside_=0;
    return active_;
  }

  void TargetChanged(bool lowered) {
    active_=false;
    outside_=0;
    transition_=lowered ? gaps_.size() : 0;
  }

  bool Active() const { return active_; }
  void Reset() { *this={}; }

 private:
  std::array<double,48> gaps_{}, waits_{};
  std::size_t next_=0, samples_=0, outside_=0, transition_=0;
  uint64_t serial_=0, evaluated_=0, reference_at_=0;
  double older_=0, recent_=0, wait_=0, reference_=0;
  bool active_=false;
};

}  // namespace hsf::fractional
