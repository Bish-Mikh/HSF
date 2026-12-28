#pragma once
#include <cmath>

namespace hsf::fractional {

// Do not invoke recovery on a workload change. Require the actual DXGI
// counts and the native selector to agree on the lower integer cadence.
inline bool NativeIntegerLock(double target,double base,double output,double native_period_ms,
                              double elapsed_ms,unsigned stock_slots,double reference) {
  if (!(target>0 && base>0 && elapsed_ms>0 && native_period_ms>0 &&
        stock_slots>1 && reference>0 && base<.95*reference)) return false;
  const double uncertainty=1000./elapsed_ms;
  const double native_base=1000./native_period_ms;
  return std::abs(output-target)<=uncertainty &&
         std::abs(output-base*stock_slots)<=uncertainty &&
         std::abs(native_base-base)<=uncertainty &&
         std::abs(native_base*stock_slots-target)<=stock_slots*uncertainty;
}
} // namespace hsf::fractional
