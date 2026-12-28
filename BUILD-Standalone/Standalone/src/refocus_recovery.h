#pragma once
#include <cmath>
#include <cstdint>

namespace hsf::fractional {

// Keep a measured FG-on reference across focus and FG changes for pacing diagnostics.
class RefocusRecovery {
 public:
  void Context(uintptr_t window, uintptr_t monitor) {
    if (!window || !monitor) return;
    if (window_!=window || monitor_!=monitor) {
      *this={};
      window_=window;
      monitor_=monitor;
    }
  }
  void Interrupt() {
    candidate_windows_=0;
  }
  void Clear() { *this={}; }

  void Observe(double target,uint32_t density,double base,double output,
               double requested,double now,bool native_lock) {
    if (!window_ || !monitor_ || !std::isfinite(target) || !std::isfinite(base) ||
        !std::isfinite(output) || !std::isfinite(requested) ||
        target<=0 || base<=0 || output<=base || requested<=1 || requested>6) return;
    if (reference_ && !FreshReference(density,now)) {
      reference_=0;
      candidate_windows_=0;
    }
    const double measured=output/base;
    if (native_lock || std::abs(measured-requested)>.15 || std::abs(output/target-1.)>.025) {
      candidate_windows_=0;
      return;
    }
    if (!candidate_windows_ || std::abs(base/candidate_-1.)>.035 ||
        candidate_density_!=density || std::abs(candidate_target_-target)>1.) {
      candidate_=base;
      candidate_windows_=1;
      candidate_density_=density;
      candidate_target_=target;
      return;
    }
    const bool fractional=std::abs(measured-std::round(measured))>.15;
    if (!reference_ || base>=.96*reference_ || fractional) {
      reference_=base;
      density_=density;
      time_=now;
    }
    candidate_=base;
  }

  double Reference() const {return reference_;}
  double FreshReference(uint32_t density,double now) const {
    return density==density_ && now-time_<=120000. ? reference_ : 0.;
  }

 private:
  uintptr_t window_=0, monitor_=0;
  uint32_t density_=0, candidate_density_=0;
  double reference_=0, time_=0, candidate_=0, candidate_target_=0;
  unsigned candidate_windows_=0;
};
} // namespace hsf::fractional
