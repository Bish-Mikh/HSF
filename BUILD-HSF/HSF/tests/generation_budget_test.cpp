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

  // Replay a ceiling near the reported Tekken operating point. The samples
  // are synthetic throughput windows, not a reconstruction of missing log data.
  budget.Reset();
  const hsf::fractional::ThroughputSample low{2.01, 44, 88.44, 20, 2.72};
  const hsf::fractional::ThroughputSample bad{2.70, 29, 78.3, 20, 14.48};
  budget.Observe(low, 120);
  budget.Observe(bad, 120);
  check(budget.Limited(), "counterproductive trial retains the safety ceiling");
  for (int i = 0; i < 11; ++i) budget.Observe(low, 120);
  check(budget.Limited(), "no immediate retry during the cooldown");
  budget.Observe(low, 120);
  check(!budget.Limited(), "a stale ceiling reopens after twelve valid windows");
  budget.Observe(bad, 120);
  check(budget.Limited(), "an unsuccessful retry restores protection");
  for (int i = 0; i < 23; ++i) budget.Observe(low, 120);
  check(budget.Limited(), "repeated failure doubles the cooldown");
  budget.Observe(low, 120);
  check(!budget.Limited(), "second cooldown eventually permits another trial");
  budget.Observe({3.0, 40, 120, 20, 5}, 120);
  check(!budget.Limited() && budget.Limit(3) == 3, "productive retry can recover the 120 FPS target");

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

  pacing.Reset();
  pacing.Observe(120,16667,true,2);
  pacing.NoteVerifiedFullPair(120,60,120);
  for (int i = 0; i < 30; ++i) cap = pacing.Observe(120,16949,true,2);
  check(cap == 0, "verified full refresh rejects a slower two-slot-only sample");
  for (int i = 0; i < 10; ++i) cap = pacing.Observe(120,8475,true,1);
  check(std::abs(cap - 118) < .02, "independent one-slot evidence still establishes an actual cap");
  for (int i = 0; i < 10; ++i) cap = pacing.Observe(144,14452,true,2);
  check(std::abs(cap - 1000000.0 / 7226) < .01, "another display starts with independent pacing evidence");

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
  // Tekken 8 at a 120 Hz tablet, from HSF.log 2026-12-04 14:17-14:18: the
  // driver meters every window (Reflex sleep ~20 ms of a 22 ms frame), the
  // game can hold 60 FPS, and 2.18x-2.40x requests drop it to 41-47 real FPS.
  {
    RenderPacingRecovery tekken;
    const hsf::fractional::ThroughputSample metered_218{2.18, 46.8, 102.7, 2.4, 19.7};
    const hsf::fractional::ThroughputSample metered_240{2.40, 41.0, 98.7, 2.9, 21.5};
    const hsf::fractional::ThroughputSample locked_2x{2.00, 60.0, 120.0, 0.9, 16.3};
    tekken.Observe(metered_218, 120, true);
    tekken.Observe(metered_218, 120, true);
    check(tekken.Active() && tekken.Limit(2.18, 120) < 2.18,
          "Tekken: a metered window below target starts a recovery trial");
    tekken.Observe(locked_2x, 120, true);
    check(!tekken.Active(), "Tekken: 60 FPS at 2x ends the trial as recovered");
    tekken.Observe(metered_240, 120, true);
    tekken.Observe(metered_240, 120, true);
    check(tekken.Active() && std::abs(tekken.Limit(3.0, 120) - 2.0) < .0001,
          "Tekken: a later metered 2.40x window recovers toward the demonstrated 60 FPS lock");
    for (int i = 0; i < 4; ++i) tekken.Observe(metered_240, 120, true);
    check(!tekken.Active(), "Tekken: a trial that does not restore the lock gives up after four windows");
    tekken.Observe(metered_240, 120, true);
    tekken.Observe(metered_240, 120, true);
    check(!tekken.Active(), "Tekken: the same failed rate is not retried immediately");
  }
  {
    RenderPacingRecovery light;
    for (int i = 0; i < 6; ++i) light.Observe({2.2, 55, 121, 12, 4.5}, 120, true);
    check(!light.Active(), "a 2.2x game with short driver waits is not a metering case");
  }
  // Synthetic windows derived from the tablet log, not GPU execution.
  {
    RenderPacingRecovery tablet;
    const hsf::fractional::ThroughputSample stuck{3.75, 32.0, 120.0, 1.2, 30.05};
    tablet.Observe(stuck, 120, true);
    tablet.Observe(stuck, 120, true);
    check(tablet.Active() && std::abs(tablet.Limit(3.75, 120) - 3.25) < .0001,
          "tablet: a target-reaching wait-bound startup is not a permanent reference");
    const hsf::fractional::ThroughputSample step{3.25, 120.0 / 3.25, 120, 1.2, 1000.0 / (120.0 / 3.25) - 1.2};
    tablet.Observe(step, 120, true);
    check(!tablet.Active(), "tablet: a productive lower ratio completes recovery");
    tablet.Observe(step, 120, true);
    tablet.Observe(step, 120, true);
    check(tablet.Active() && std::abs(tablet.Limit(3.25, 120) - 2.75) < .0001,
          "tablet: a further wait-bound rate can be probed");
    const hsf::fractional::ThroughputSample short_output{2.75, 42.8, 117.7, 2.0, 21.36};
    tablet.Observe(short_output, 120, true);
    check(tablet.Active(), "tablet: a faster rate alone is not sufficient below target tolerance");
    for (int i = 0; i < 3; ++i) tablet.Observe(short_output, 120, true);
    check(!tablet.Active(), "tablet: an unsuccessful trial releases its limit");
    tablet.Observe(step, 120, true);
    tablet.Observe(step, 120, true);
    check(!tablet.Active(), "tablet: a failed trial is not immediately repeated from its starting rate");
  }
  {
    RenderPacingRecovery direct;
    for (int i = 0; i < 8; ++i) direct.Observe({2.3, 60, 138, 16.2, .47}, 138, true);
    check(!direct.Active(), "direct: the validated 138 FPS rate with short waits is unchanged");
    for (int i = 0; i < 8; ++i) direct.Observe({2.0, 60, 120, 1.67, 15}, 120, true);
    check(!direct.Active(), "direct: the existing 2x floor does not trigger recovery");
  }
  {
    using hsf::fractional::ProvenPacingPoint;
    ProvenPacingPoint hold;
    const hsf::fractional::ThroughputSample slow{3.0, 40, 120, 1.8, 23.2};
    const hsf::fractional::ThroughputSample fast{2.0, 60, 120, 1.7, 15};
    hold.Observe(slow, 120, true);
    check(hold.Limit(3, 120) == 3, "proven: initial slow point permits lower recovery requests");
    hold.Observe(fast, 120, true);
    check(hold.Limit(3, 120) == 2, "proven: recovered 60 real FPS survives trial release");
    for (int i = 0; i < 12; ++i) hold.Observe(slow, 120, true);
    check(hold.Limit(3, 120) == 2, "proven: metered 40 FPS cannot displace the better operating point");
    hold.Observe({2, 40, 80, 2, 23}, 120, true);
    check(hold.Limit(3, 120) == 2, "proven: a transient shortfall does not release the point");
    hold.Observe(fast, 120, true);
    for (int i = 0; i < 7; ++i) hold.Observe({2, 35, 70, 25, 3.57}, 120, true);
    check(hold.Limit(3, 120) == 2, "proven: bounded settling grace");
    hold.Observe({2, 35, 70, 25, 3.57}, 120, true);
    check(hold.Limit(3.5, 120) == 3.5, "proven: sustained workload shortfall restores normal scheduling");
    hold.Observe(fast, 120, true);
    check(hold.Limit(3, 138) == 3, "proven: old target does not constrain new target");
    hold.Observe({2.3, 60, 138, 16.2, .47}, 138, true);
    check(hold.Limit(2.4, 138) == 2.4, "proven: unmetered direct-display rate unchanged");
    hold.Observe(fast, 120, true);
    hold.Observe(fast, 120, false);
    check(hold.Limit(3, 120) == 3, "proven: reset when driver metering ends");
    hold.Observe({2, 40, 120, 1.8, 23.2}, 120, true);
    check(hold.Held() == 0, "proven: mismatched requested and actual counts are not evidence");
    hold.Observe(fast, 120, true);
    hold.Reset();
    check(hold.Held() == 0, "proven: configuration reset clears held point");
  }
  return failures ? 1 : 0;
}
