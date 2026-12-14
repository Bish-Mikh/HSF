#pragma once

#include <cstdint>

namespace hsf::fractional {

struct Stats {
  float real_fps = 0, generated_fps = 0, submitted_fps = 0, multiplier = 0;
  float reconstructed_fps = 0, native_generated_fps = 0;
  float real_p95_ms = 0, budget_ceiling = 0;
  float pacing_target = 0, refresh = 0, native_period_ms = 0, requested_ratio = 0, driver_cap = 0;
  uint32_t target = 0, max_generated = 0;
  uint64_t phases = 0, rejected = 0;
  uint64_t native_skips = 0, recovered_skips = 0;
  uint64_t recovery_trials = 0;
  uint32_t expected_count = 0, expected_index = 0, seen_count = 0, seen_index = 0, stock_count = 0;
  bool vendor_dynamic = false, active = false, measured = false, reflex_driven = false;
  bool render_recovery = false;
};

void Configure(uint32_t target, bool vendor_dynamic, bool reset);
void BeforePresent(bool usable, double now_ms, void (*log)(const char*));
void AfterPresent(double now_ms, unsigned submitted, bool valid, double sync_ms);
void Stop(bool exiting, void (*log)(const char*));
Stats Read();
bool InstallNative(void (*log)(const char*));
#ifdef NATIVE_PROVIDER_PROBE
void ProbeProviders(void (*log)(const char*));
#endif

}  // namespace hsf::fractional
