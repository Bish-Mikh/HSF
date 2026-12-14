#pragma once
#include "pacing_policy.h"

namespace hsf::fractional {
inline constexpr wchar_t kOverlayIntegerMapping[]=L"Local\\NativeFractionalDLSSG.Verified.v3.%lu";

// Same 500 ms submission window and two-window exact integer confirmation
// as the HSF overlay. Isolated from the controller's 2000 ms observation.
class OverlayIntegerMeter {
 public:
  struct Sample { bool publish=false; uint64_t payload=0; };
  Sample Observe(const void* owner,uint64_t real,uint64_t generated,double now_ms,
                 float requested,bool dynamic) {
    if (!owner || !dynamic || !std::isfinite(now_ms) || !std::isfinite(requested) ||
        requested<1.f || requested>6.f) {
      *this={};
      return {true,0};
    }
    const auto elapsed=now_ms-start_;
    if (owner!=owner_ || real<real_ || generated<generated_ || elapsed<0 || elapsed>2000.) {
      *this={};
      owner_=owner; real_=real; generated_=generated; start_=now_ms;
      return {true,0};
    }
    if (elapsed<500.) return {};
    const auto delta_real=real-real_, delta_generated=generated-generated_;
    const auto integer=ExactSubmittedInteger(delta_real,delta_generated,requested);
    const double base=1000.*static_cast<double>(delta_real)/elapsed;
    const auto tenths=base>0 && base<6553. ? static_cast<uint64_t>(std::lround(base*10.)) : 0u;
    const bool verified=integer && integer==last_integer_ && tenths;
    last_integer_=integer;
    real_=real; generated_=generated; start_=now_ms;
    return {true,verified ? (tenths<<16)|(integer*100u) : 0};
  }
 private:
  const void* owner_=nullptr;
  uint64_t real_=0,generated_=0;
  double start_=0;
  unsigned last_integer_=0;
};
} // namespace hsf::fractional
