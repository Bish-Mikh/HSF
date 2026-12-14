#include "../src/generation_budget.h"

#include <cstdio>

using hsf::fractional::GenerationBudget;
using hsf::fractional::PacingTarget;
using hsf::fractional::RenderCadence;
using hsf::fractional::DriverPacingInterval;
using hsf::fractional::RenderPacingRecovery;

int main() {
  GenerationBudget budget;
  unsigned failures = 0;
  const auto check = [&](bool expect, const char* result) {
    std::printf("%s %s\n", expect ? "ok" : "FAIL", result);
    if (!expect) ++failures;
  };

  budget.Observe({2.00, 32.0, 64.0, 28, 3.25}, 85);
  budget.Observe({2.20, 31.8, 70.0, 28, 3.45}, 85);
  check(!budget.Limited(), "productive generation can increase");
  budget.Observe({2.45, 29.9, 73.0, 28, 5.45}, 85);
  check(!budget.Limited() && budget.Limit(3.0) == 2.45, "hold a marginal increase while confirming its cost");
  budget.Observe({2.45, 29.9, 73.0, 28, 5.45}, 85);
  check(budget.Limited() && budget.Limit(3.0) == 2.20, "real-FPS loss with declining output returns to the last good ratio");
  for (int i = 0; i < 4; ++i) budget.Observe({2.20, 31.8, 70.0, 28, 3.45}, 85);
  check(budget.Limited(), "persistent generation backpressure does not request another increase");
  budget.Observe({2.20, 24.0, 53.0, 38, 3.40}, 85);
  budget.Observe({2.20, 24.0, 53.0, 38, 3.40}, 85);
  check(!budget.Limited(), "a real workload change at the backed-off ratio reopens the budget");
  budget.Observe({2.69, 24.0, 64.6, 38, 3.45}, 85);
  check(!budget.Limited() && budget.Limit(3.54) == 3.54, "slower rendering with sustainable output can still reach the target");

  budget.Reset();
  budget.Observe({2.10, 40.0, 84.0, 24, 1}, 85);
  budget.Observe({2.25, 38.2, 85.9, 24, 2.2}, 85);
  check(!budget.Limited(), "a ratio that reaches the output target stays available");

  check(PacingTarget(144, 144, 120) == 120, "a 120 Hz output limits an otherwise 144 FPS request");
  check(PacingTarget(144, 138, 144) == 138, "a lower native target is respected");
  check(PacingTarget(120, 144, 144) == 120, "a lower user cap is respected");
  check(PacingTarget(144, 144, 144) == 144, "no independent Reflex cap");
  budget.Reset();
  budget.Observe({2.00, 60.0, 120.0, 13, 3.66}, 144);
  budget.Observe({2.25, 60.0, 135.0, 13, 3.66}, 144);
  budget.Observe({2.40, 60.0, 144.0, 13, 3.66}, 144);
  check(!budget.Limited(), "a sustained 60 FPS game lock can reach 144 FPS");
  budget.Observe({2.58, 57.0, 119.0, 13, 4.54}, 144);
  budget.Observe({2.58, 57.0, 119.0, 13, 4.54}, 144);
  check(!budget.Limited(), "a window that did not present the new ratio cannot establish its throughput");
  budget.Reset();
  budget.Observe({2.10, 30.0, 63.0, 29, 4.33}, 85);
  budget.Observe({2.60, 23.0, 59.8, 30, 13.48}, 85);
  check(budget.Limited() && budget.Limit(3.0) == 2.10, "severe counterproductive generation backs off immediately");

  RenderCadence cadence;
  for (int i = 0; i < 90; ++i) cadence.Observe(i % 3 == 0 ? 21.68 : 14.16);
  check(cadence.Stable() && std::abs(cadence.Period() - 1000.0 / 60) < .4,
        "driver-slot jitter preserves a steady 60 FPS render cadence");
  for (int i = 0; i < 8; ++i) cadence.Observe(27);
  check(!cadence.Stable(), "a sustained render slowdown loses cadence confidence");
  cadence.Reset();
  check(!cadence.Stable(), "reset clears cadence confidence");

  DriverPacingInterval pacing;
  double cap = 0;
  for (int i = 0; i < 30; ++i) cap = pacing.Observe(144, 16660 + i, true);
  check(cap == 0, "ordinary render periods do not establish a driver cap");
  for (int i = 0; i < 30; ++i) cap = pacing.Observe(144, 21678, true);
  check(cap == 0, "one repeated slot count alone does not establish a driver cap");
  for (int i = 0; i < 60; ++i) {
    const double us = i % 3 == 0 ? 7226 : i % 3 == 1 ? 21678 : 15550;
    cap = pacing.Observe(144, us, true);
  }
  check(std::abs(cap - 1000000.0 / 7226) < .01, "recover Tekken's driver cadence from timing samples");
  for (int i = 0; i < 125; ++i) cap = pacing.Observe(144, 16667, true);
  check(cap == 0, "a stale driver target expires");
  for (int i = 0; i < 30; ++i) cap = pacing.Observe(120, i % 2 ? 8600 : 25800, true);
  check(std::abs(cap - 1000000.0 / 8600) < .01, "derive a different driver's cap at 120 Hz");
  check(pacing.Observe(120, 25800, false) == 0, "clear the inferred cap when the driver relinquishes metering");
  for (int i = 0; i < 10; ++i) cap = pacing.Observe(144, 21678, true, 3);
  check(std::abs(cap - 1000000.0 / 7226) < .01, "a documented three-slot wait recovers the native cap without a 1x sample");

  RenderPacingRecovery recovery;
  constexpr double target = 1000000.0 / 7226;
  const hsf::fractional::ThroughputSample full_rate{target / 60, 60, target, 11.6, 5.07};
  const hsf::fractional::ThroughputSample paced_rate{3, target / 3, target, 2.23, 19.45};
  recovery.Observe(full_rate, target, true);
  recovery.Observe(paced_rate, target, true);
  check(!recovery.Active(), "one short window cannot establish a Reflex pacing lock");
  recovery.Observe(paced_rate, target, true);
  check(recovery.Active() && std::abs(recovery.Limit(3, target) - full_rate.ratio) < .0001,
        "Tekken launch-to-NR timing tries the previous 60 FPS render rate");
  recovery.Observe(full_rate, target, true);
  check(!recovery.Active() && recovery.Limit(full_rate.ratio, target) == full_rate.ratio,
        "release the recovery ceiling when render cadence recovers");

  for (int i = 0; i < 4; ++i) recovery.Observe({3, 46, 138, 18, 3.74}, target, true);
  check(!recovery.Active(), "a slower workload with short waits keeps the usual generation target");
  for (int i = 0; i < 6; ++i) recovery.Observe(paced_rate, target, true);
  check(!recovery.Active(), "an unsuccessful recovery trial restores ordinary scheduling");
  for (int i = 0; i < 8; ++i) recovery.Observe(paced_rate, target, true);
  check(!recovery.Active(), "the same pacing cannot trigger repeated unsuccessful trials");
  RenderPacingRecovery start_locked;
  start_locked.Observe(paced_rate, target, true);
  start_locked.Observe(paced_rate, target, true);
  check(start_locked.Active() && std::abs(start_locked.Limit(3, target) - 2.5) < .0001,
        "a cold start with clear driver sleep tries fewer slots");
  return failures ? 1 : 0;
}
