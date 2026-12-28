#include "../src/dfg_clamp_policy.h"
#include "../src/generation_budget.h"
#include <cassert>
#include <cmath>
#include <cstdio>

using namespace hsf::fractional;

int main() {
  // 1. RecentCadence 4-frame window average & reset.
  RecentCadence rc;
  assert(!rc.Ready() && rc.Period() == 0.0);
  rc.Observe(16.0);
  rc.Observe(16.0);
  rc.Observe(20.0);
  assert(!rc.Ready());
  rc.Observe(20.0);
  assert(rc.Ready() && std::abs(rc.Period() - 18.0) < 1e-9);
  rc.Observe(12.0);
  assert(rc.Ready() && std::abs(rc.Period() - 17.0) < 1e-9);
  rc.Reset();
  assert(!rc.Ready() && rc.Period() == 0.0);

  // 2. RetainedDriverCap save, compatible match, MatchesReflex, and invalidation.
  RetainedDriverCap cap;
  assert(!cap.Valid());
  cap.Save(0x1001, 144.0, 1, 6944, true, 138.39, 144, true);
  assert(cap.Valid() && std::abs(cap.CapFps() - 138.39) < 1e-6 && cap.ObservedDensity() == 144);
  assert(cap.BelowRefresh());
  assert(!cap.InvalidatedByDisplay(0x1001, 144.0));
  assert(cap.MatchesReflex(1, 6944, true));
  assert(cap.Matches(0x1001, 144.0, 1, 6944, true));
  // Genuine Reflex mode / constraining limit / unknown changes fail MatchesReflex and Matches.
  assert(!cap.MatchesReflex(0, 6944, true));
  assert(!cap.MatchesReflex(2, 6944, true));
  assert(!cap.MatchesReflex(1, 8333, true));
  assert(!cap.MatchesReflex(1, 6944, false));
  // Uncapped (0) <-> 144 FPS (6944 us) share the same 138.39 FPS VRR ceiling.
  assert(cap.MatchesReflex(1, 0, true));
  assert(cap.Matches(0x1001, 144.0, 1, 0, true));
  // Transient bounce away and back still matches original resumed Reflex config.
  assert(cap.MatchesReflex(1, 6944, true));
  assert(cap.Matches(0x1001, 144.0, 1, 6944, true));
  // Monitor change invalidates.
  assert(cap.InvalidatedByDisplay(0x2002, 144.0));
  assert(!cap.Matches(0x2002, 144.0, 1, 6944, true));
  // Refresh change (> 0.5 Hz) invalidates.
  assert(cap.InvalidatedByDisplay(0x1001, 120.0));
  assert(!cap.Matches(0x1001, 120.0, 1, 6944, true));
  // Reflex mode / constraining limit / known changes fail Matches.
  assert(!cap.Matches(0x1001, 144.0, 0, 6944, true));
  assert(!cap.Matches(0x1001, 144.0, 2, 6944, true));
  assert(!cap.Matches(0x1001, 144.0, 1, 8333, true));
  assert(!cap.Matches(0x1001, 144.0, 1, 6944, false));
  // Refresh cap (below_refresh=false) saves, restores, and invalidates cleanly.
  cap.Save(0x1001, 144.0, 1, 6944, true, 144.0, 144, false);
  assert(cap.Valid() && !cap.BelowRefresh());
  assert(cap.Matches(0x1001, 144.0, 1, 6944, true));
  assert(cap.InvalidatedByDisplay(0x1001, 120.0));
  cap.Reset();
  assert(!cap.Valid());

  // 3. StepClampedRatio: steady mode preserves +-0.025 slew when recent cadence matches current ratio.
  double r = StepClampedRatio(3.50, 3.80, 2.0, 6.0, false, true, true, 138.0, 25.3623);
  assert(std::abs(r - 3.525) < 1e-9);
  r = StepClampedRatio(3.50, 3.20, 2.0, 6.0, false, true, true, 138.0, 25.3623);
  assert(std::abs(r - 3.475) < 1e-9);
  // Even in steady mode, if measured cadence sped up (25.0 ms -> 3.45x) and bounded < current_ratio, cap output to instant_ratio.
  r = StepClampedRatio(3.50, 3.20, 2.0, 6.0, false, true, true, 138.0, 25.0);
  assert(std::abs(r - 3.45) < 1e-9);

  // 4. Sudden GPU speedup (5.58x -> 2.42x at 16.6 ms = ~60.2 real FPS, target 138):
  // downward step must drop immediately to prevent output > target.
  const double instant_down = 138.0 * 16.6 / 1000.0;  // 2.2908
  r = StepClampedRatio(5.58, 2.42, 2.0, 6.0, false, true, false, 138.0, 16.6);
  assert(std::abs(r - 2.42) < 1e-9);
  r = StepClampedRatio(5.58, 2.20, 2.0, 6.0, false, true, false, 138.0, 16.6);
  assert(std::abs(r - instant_down) < 1e-9);

  // 5. Sudden GPU slowdown (!steady): tracks upward toward instant_ratio without exceeding bounded.
  const double instant_up = 138.0 * 27.5 / 1000.0;  // 3.795
  r = StepClampedRatio(2.42, 4.00, 2.0, 6.0, false, true, false, 138.0, 27.5);
  assert(std::abs(r - instant_up) < 1e-9);
  r = StepClampedRatio(2.42, 3.60, 2.0, 6.0, false, true, false, 138.0, 27.5);
  assert(std::abs(r - 3.60) < 1e-9);

  // 6. Clamps cleanly to [minimum, ceiling].
  r = StepClampedRatio(0.0, 7.5, 2.0, 6.0, false, true, true, 138.0, 50.0);
  assert(std::abs(r - 6.0) < 1e-9);
  r = StepClampedRatio(2.5, 1.5, 1.0, 2.0, true, true, true, 138.0, 10.0);
  assert(std::abs(r - 1.5) < 1e-9);

  // 7. DriverPacingInterval: automatic cap detection without false confirmations.
  {
    DriverPacingInterval dpi;
    double detected = 0.0;
    for (int i = 0; i < 16; ++i) {
      const double wobble = (i % 2 == 0) ? 28903.0 : 28898.0;  // 4 * 7226 us +/-5 us
      detected = dpi.Observe(144.0, wobble, true, 0, 4);
    }
    assert(!dpi.RefreshCapConfirmed());
    assert(std::abs(detected - 138.39) < 0.15);
  }
  {
    DriverPacingInterval dpi;
    double detected = 0.0;
    for (int i = 0; i < 16; ++i) {
      const double wobble = (i % 2 == 0) ? 20833.0 : 20835.0;  // 3 * 6944.4 us
      detected = dpi.Observe(144.0, wobble, true, 0, 3);
    }
    assert(dpi.RefreshCapConfirmed());
    assert(detected == 0.0);
  }
  {
    DriverPacingInterval dpi;
    double detected = 0.0;
    for (int i = 0; i < 32; ++i) {
      detected = dpi.Observe(144.0, 6944.4, true, 0, 1);
    }
    assert(!dpi.RefreshCapConfirmed());
    assert(detected == 0.0);
  }
  {
    DriverPacingInterval dpi;
    double detected = 0.0;
    for (int i = 0; i < 64; ++i) {
      const double jitter = 23652.0 + ((i * 37) % 9 - 4) * 50.0;  // ~42.1 FPS unquantized
      detected = dpi.Observe(144.0, jitter, true, 0, 3);
    }
    assert(!dpi.RefreshCapConfirmed());
    assert(detected == 0.0);
  }

  // 8. DfgClampProbeTracker: defers cap=0 freeze in unquantized bands, triggers cleanly on real lock.
  {
    DfgClampProbeTracker probe;
    assert(probe.Observe(true, false, 144.0, 28900, 4, 28.9, true, true) ==
           DfgClampProbeTracker::Decision::confirmed_vrr);
    assert(probe.Observe(false, true, 144.0, 20833, 3, 20.8, true, true) ==
           DfgClampProbeTracker::Decision::confirmed_refresh);
  }
  {
    // Unquantized fluctuating 42.1 FPS (23652 us +/- 200-600 us): stays probing > 120 frames.
    DfgClampProbeTracker probe;
    for (int i = 0; i < 125; ++i) {
      const uint64_t period = static_cast<uint64_t>(23652 + ((i % 5) - 2) * 200);
      const auto d = probe.Observe(false, false, 144.0, period, 3, 23.65, true, false);
      assert(d == DfgClampProbeTracker::Decision::probing);
    }
  }
  {
    // Unquantized static wall at 42.1 FPS (23652 us +/- 10 us, slot sample 7884 us > 1.10 * 6944): stays probing.
    DfgClampProbeTracker probe;
    for (int i = 0; i < 125; ++i) {
      const uint64_t period = static_cast<uint64_t>(23652 + (i % 2 ? 10 : -10));
      const auto d = probe.Observe(false, false, 144.0, period, 3, 23.65, true, true);
      assert(d == DfgClampProbeTracker::Decision::probing);
    }
  }
  {
    // Sustained jittery integer lock (+/-15 us, max step 30 us <= 35 us, at 3 * 7226 us, wait_bound=true): fallback_lock at frame 90.
    DfgClampProbeTracker probe;
    DfgClampProbeTracker::Decision last = DfgClampProbeTracker::Decision::probing;
    for (int i = 0; i < 90; ++i) {
      const uint64_t period = static_cast<uint64_t>(21678 + ((i % 3) - 1) * 15);
      last = probe.Observe(false, false, 144.0, period, 3, 21.68, true, true);
      if (i < 89) assert(last == DfgClampProbeTracker::Decision::probing);
    }
    assert(last == DfgClampProbeTracker::Decision::fallback_lock);
  }

  // 9. V4 display-invalidation predicate across FG Off -> On (cap_refresh reset to 0) and live switches.
  {
    auto display_changed = [](double cap_refresh, double refresh,
                              const RetainedDriverCap& saved, uintptr_t monitor) {
      return (cap_refresh > 0.0 && std::abs(cap_refresh - refresh) > 0.5) ||
             saved.InvalidatedByDisplay(monitor, refresh);
    };

    RetainedDriverCap saved;
    saved.Save(0x1001, 144.0, 1, 6944, true, 138.39, 144, true);

    // Compatible FG Off -> On resume (cap_refresh == 0, same monitor & refresh & Reflex): preserves retained cap.
    assert(!display_changed(0.0, 144.0, saved, 0x1001));
    assert(saved.Matches(0x1001, 144.0, 1, 6944, true));

    // Genuine refresh change across FG Off -> On (cap_refresh == 0, 144 -> 120 Hz): invalidates.
    assert(display_changed(0.0, 120.0, saved, 0x1001));
    assert(!saved.Matches(0x1001, 120.0, 1, 6944, true));

    // Genuine monitor change across FG Off -> On (cap_refresh == 0, 0x1001 -> 0x2002): invalidates.
    assert(display_changed(0.0, 144.0, saved, 0x2002));
    assert(!saved.Matches(0x2002, 144.0, 1, 6944, true));

    // Genuine live refresh change even when no saved cap exists yet: invalidates.
    RetainedDriverCap empty;
    assert(display_changed(144.0, 120.0, empty, 0x1001));

    // Genuine Reflex mode or constraining frameLimitUs change: invalidates.
    assert(!saved.MatchesReflex(0, 6944, true) && !saved.Matches(0x1001, 144.0, 0, 6944, true));
    assert(!saved.MatchesReflex(2, 6944, true) && !saved.Matches(0x1001, 144.0, 2, 6944, true));
    assert(!saved.MatchesReflex(1, 8333, true) && !saved.Matches(0x1001, 144.0, 1, 8333, true));
    assert(!saved.MatchesReflex(1, 7407, true) && !saved.Matches(0x1001, 144.0, 1, 7407, true));
    assert(!saved.MatchesReflex(1, 7246, true) && !saved.Matches(0x1001, 144.0, 1, 7246, true));
    // Non-constraining uncapped (0) <-> 6944 us transition shares 138.39 FPS ceiling.
    assert(saved.MatchesReflex(1, 0, true) && saved.Matches(0x1001, 144.0, 1, 0, true));
  }

  // 10. V5 effective-ceiling generality across refresh rates, saved-uncapped, constraining caps, and non-VRR.
  {
    RetainedDriverCap cap0;
    cap0.Save(0x1001, 144.0, 1, 0, true, 138.39, 144, true);
    assert(cap0.MatchesReflex(1, 6944, true) && cap0.Matches(0x1001, 144.0, 1, 6944, true));
    assert(!cap0.MatchesReflex(1, 8333, true));

    // 120 Hz VRR (~115.8 FPS): 8333 us <-> 0 matches; 9091 us (110 FPS) invalidates.
    RetainedDriverCap cap120;
    cap120.Save(0x1002, 120.0, 1, 8333, true, 115.8, 120, true);
    assert(cap120.MatchesReflex(1, 0, true) && cap120.Matches(0x1002, 120.0, 1, 0, true));
    assert(!cap120.MatchesReflex(1, 9091, true));

    // 240 Hz VRR (~225.0 FPS): 4167 us <-> 0 matches; 5000 us (200 FPS) invalidates.
    RetainedDriverCap cap240;
    cap240.Save(0x1003, 240.0, 1, 4167, true, 225.0, 240, true);
    assert(cap240.MatchesReflex(1, 0, true) && cap240.Matches(0x1003, 240.0, 1, 0, true));
    assert(!cap240.MatchesReflex(1, 5000, true));

    // Saved under constraining 7407 us (135 FPS) cap: raising limit to 6944 or 0 forces re-probe.
    RetainedDriverCap constrained;
    constrained.Save(0x1001, 144.0, 1, 7407, true, 135.0, 144, true);
    assert(!constrained.MatchesReflex(1, 6944, true));
    assert(!constrained.MatchesReflex(1, 0, true));
    assert(constrained.MatchesReflex(1, 7407, true));

    // Non-VRR refresh cap (144.0 Hz, below_refresh=false): 6944 <-> 0 matches; 7143 us (140 FPS) invalidates.
    RetainedDriverCap nonvrr;
    nonvrr.Save(0x1001, 144.0, 1, 6944, true, 144.0, 144, false);
    assert(nonvrr.MatchesReflex(1, 0, true) && nonvrr.Matches(0x1001, 144.0, 1, 0, true));
    assert(!nonvrr.MatchesReflex(1, 7143, true));
  }

  // 11. V6 conditional lock-recovery gating, transition hygiene, and GenerationBudget independence.
  {
    assert(DfgClampHonored(true, 0));
    assert(!DfgClampHonored(true, 1));
    assert(!DfgClampHonored(true, 3));
    assert(!DfgClampHonored(false, 0));
    assert(!DfgClampHonored(false, 2));

    // Unclamped fallback (!DfgClampHonored): RenderPacingRecovery and ProvenPacingPoint activate cleanly.
    RenderPacingRecovery recovery;
    ProvenPacingPoint proven;
    const ThroughputSample fast_55{2.51, 55.0, 138.0, 6.0, 12.18};
    const ThroughputSample drop_38{3.63, 38.0, 138.0, 8.0, 18.31};
    assert(!DfgClampHonored(false, 2));
    proven.Observe(fast_55, 138.0, true);
    recovery.Observe(fast_55, 138.0, true);
    assert(proven.Held() > 0.0 && std::abs(proven.Held() - (138.0 / 55.0)) < 0.01);
    proven.Observe(drop_38, 138.0, true);
    recovery.Observe(drop_38, 138.0, true);
    recovery.Observe(drop_38, 138.0, true);
    assert(recovery.Active());
    assert(recovery.Limit(3.63, 138.0) < 2.60);

    // Transition hygiene: resetting both clears active trial and held limit so desired isn't clamped.
    proven.Reset();
    recovery = {};
    assert(!recovery.Active() && proven.Held() == 0.0);
    assert(std::abs(proven.Limit(recovery.Limit(3.63, 138.0), 138.0) - 3.63) < 1e-9);

    // Driver ignoring maxMultiplier=1 (!DfgClampHonored(true, 2)): fallback protection still active.
    assert(!DfgClampHonored(true, 2));

    // GenerationBudget remains active and sets Ceiling() > 0 even when DfgClampHonored(true, 0) skips recovery.
    GenerationBudget budget;
    assert(DfgClampHonored(true, 0));
    budget.Observe({2.50, 48.0, 120.0, 18.0, 2.8}, 138.0);
    budget.Observe({3.20, 38.0, 121.6, 23.0, 3.3}, 138.0);
    budget.Observe({3.20, 38.0, 121.6, 23.0, 3.3}, 138.0);
    assert(budget.Limited() && std::abs(budget.Ceiling() - 2.50) < 1e-9);
    assert(std::abs(budget.Limit(3.63) - 2.50) < 1e-9);
  }

  // 12. IsReflexSyncPeriod & DriverPacingInterval: non-VRR ReflexSync 144 Hz / 120 Hz vs VRR ON vs GPU-bound.
  {
    assert(IsReflexSyncPeriod(33720.0, 5, 144.0));
    assert(IsReflexSyncPeriod(26776.0, 4, 144.0));
    assert(IsReflexSyncPeriod(12888.0, 2, 144.0));
    assert(IsReflexSyncPeriod(24999.0, 3, 120.0));
    // Reject VRR 7226 us/slot across 2x..5x.
    assert(!IsReflexSyncPeriod(14452.0, 2, 144.0));
    assert(!IsReflexSyncPeriod(21678.0, 3, 144.0));
    assert(!IsReflexSyncPeriod(28904.0, 4, 144.0));
    assert(!IsReflexSyncPeriod(36130.0, 5, 144.0));
    // Reject GPU-bound 45,526 us / 6 at 144 Hz (6 * 6944 = 41,664 us).
    assert(!IsReflexSyncPeriod(45526.0, 6, 144.0));
    assert(!IsReflexSyncPeriod(33720.0, 1, 144.0));

    DriverPacingInterval dpi;
    double detected = 0.0;
    for (int i = 0; i < 16; ++i) {
      const double sample = (i % 2 == 0) ? 33720.0 : 33719.0;  // 5 * 6944 - 1000 us
      detected = dpi.Observe(144.0, sample, true, 0, 5);
    }
    assert(dpi.RefreshCapConfirmed());
    assert(detected == 0.0);

    // GPU-bound 45.5 ms / 6x with jitter must NOT confirm refresh cap.
    DriverPacingInterval gpu_dpi;
    for (int i = 0; i < 32; ++i) {
      const double gpu = 45526.0 + ((i % 5) - 2) * 200.0;
      gpu_dpi.Observe(144.0, gpu, true, 0, 6);
    }
    assert(!gpu_dpi.RefreshCapConfirmed());

    // VRR 7226 us/slot still confirms 138.39 FPS (RefreshCapConfirmed() == false).
    DriverPacingInterval vrr_dpi;
    for (int i = 0; i < 16; ++i) {
      detected = vrr_dpi.Observe(144.0, (i % 2 == 0) ? 28904.0 : 28902.0, true, 0, 4);
    }
    assert(!vrr_dpi.RefreshCapConfirmed());
    assert(std::abs(detected - 138.39) < 0.15);

    // DfgClampProbeTracker accepts steady ReflexSync 33720 us fallback if wait-bound.
    DfgClampProbeTracker probe;
    DfgClampProbeTracker::Decision last = DfgClampProbeTracker::Decision::probing;
    for (int i = 0; i < 90; ++i) {
      last = probe.Observe(false, false, 144.0, 33720, 5, 33.72, true, true);
    }
    assert(last == DfgClampProbeTracker::Decision::fallback_lock);
  }

  // 13. ComputePresentQueueUs & FixedRefreshQueuePacer closed-loop non-VRR feedback.
  {
    // Separate submit (2 ms) & present (0.8 ms) with 1 ms handoff gap -> 1.8 ms queue.
    assert(ComputePresentQueueUs(10000, 10200, 12200, 13000, 13800) == 1800);
    // Heavy CPU submit (8 ms) with tiny handoff/present wait (1.4 ms) -> only 1.4 ms queue (no false trigger).
    assert(ComputePresentQueueUs(10000, 10100, 18100, 18200, 19400) == 1400);
    // Present nested inside submit window, total span 4 ms -> submit covers up to present_start (1800 us), leaving 2200 us.
    assert(ComputePresentQueueUs(10000, 10200, 14000, 12000, 14000) == 2200);
    // Missing submit markers -> fallback to present_end - sim_end.
    assert(ComputePresentQueueUs(10000, 0, 0, 86000, 87700) == 77700);
    // 138.8 ms trapped spike with 2 ms submit -> 136.8 ms queue.
    assert(ComputePresentQueueUs(10000, 10500, 12500, 145000, 148800) == 136800);

    FixedRefreshQueuePacer pacer;
    // Never engages on VRR ON (!eligible_non_vrr).
    auto out = pacer.Observe(false, 144.0, 3.0, 80000.0);
    assert(!out.active && !out.draining && out.limit_us == 0);

    // Healthy 2-4 ms queue on 144 Hz non-VRR: continuous pacing active at ceil(ratio * vblank), draining=false.
    for (int i = 0; i < 10; ++i) {
      out = pacer.Observe(true, 144.0, 4.87, 3000.0);
      assert(out.active && !out.draining && out.limit_us == 33820);  // ceil(4.87 * 6944.444)
      assert(1000000.0 * 4.87 / static_cast<double>(out.limit_us) <= 144.0 + 1e-6);
    }

    // Isolated 1-frame moderate spike (> 2*vblank = 13889 us, < 4*vblank = 27778 us) stays draining=false, then settles.
    out = pacer.Observe(true, 144.0, 4.87, 16000.0);
    assert(out.active && !out.draining && out.limit_us == 33820);
    out = pacer.Observe(true, 144.0, 4.87, 4000.0);
    assert(out.active && !out.draining && out.limit_us == 33820);

    // Engages draining on 2 consecutive moderate spikes at 120 Hz (vblank=8333.33, engage=16666.67, target=8333.33).
    out = pacer.Observe(true, 120.0, 2.50, 18000.0);
    assert(out.active && !out.draining && out.limit_us == 20834);
    assert(1000000.0 * 2.50 / static_cast<double>(out.limit_us) <= 120.0 + 1e-6);
    out = pacer.Observe(true, 120.0, 2.50, 23333.33);
    assert(out.engaged_now && out.active && out.draining && std::abs(out.held_ratio - 2.50) < 1e-9);
    // Expected: ceil(2.50 * 8333.333 + (23333.333 - 8333.333)/5) = ceil(20833.333 + 3000) = 23834.
    assert(out.limit_us == 23834);

    // Upward ratio inflation (e.g. 3.10x while draining) does NOT raise held_ratio; genuine drop to 2.20x DOES lower it.
    out = pacer.Observe(true, 120.0, 3.10, 23333.33);
    assert(out.active && out.draining && std::abs(out.held_ratio - 2.50) < 1e-9 && out.limit_us == 23834);
    out = pacer.Observe(true, 120.0, 2.20, 23333.33);
    assert(out.active && out.draining && std::abs(out.held_ratio - 2.20) < 1e-9);
    // Expected: ceil(2.20 * 8333.333 + 3000) = ceil(21333.333) = 21334.
    assert(out.limit_us == 21334);

    // Immediate drain release when queue drops <= target (8333 us at 120 Hz), returning cleanly to continuous pacing.
    out = pacer.Observe(true, 120.0, 2.20, 8000.0);
    assert(out.released_now && out.active && !out.draining && out.limit_us == 18334);
    assert(1000000.0 * 2.20 / static_cast<double>(out.limit_us) <= 120.0 + 1e-6);

    // 1.15x Sub-2x at 120 Hz never exceeds 120.000 Hz effective sink rate.
    out = pacer.Observe(true, 120.0, 1.15, 4000.0);
    assert(out.active && !out.draining && out.limit_us == 9584);
    assert(1000000.0 * 1.15 / static_cast<double>(out.limit_us) <= 120.0 + 1e-6);

    // Severe cold-start spike (>= 4*vblank = 33,333 us at 120 Hz) engages draining immediately, caps adjust at 10,000 us.
    out = pacer.Observe(true, 120.0, 3.00, 77700.0);
    assert(out.engaged_now && out.active && out.draining && out.limit_us == 35000);  // 3 * 8333.33 + 10000
    // Transition to VRR / disabled resets cleanly.
    out = pacer.Observe(false, 120.0, 3.00, 77700.0);
    assert(out.released_now && !out.active && !out.draining && out.limit_us == 0);
  }

  // 14. UnblockedWorkDesired: breaks VSync / Reflex sleep traps without touching steady GPU-bound operation.
  {
    // Healthy GPU-bound 4.87x (work 24 ms, sleep 0.3 ms, queue 1.2 ms): untouched.
    double d = UnblockedWorkDesired(3.50, 24.3, 144.0, 23.8, 0.3, 1.2, 13.89, false);
    assert(std::abs(d - 3.50) < 1e-9);

    // Trapped at 4.00x behind 27.8 ms VSync/sleep while gpu_exec dropped to 11.6 ms: drops immediately to 1.737x.
    d = UnblockedWorkDesired(4.00, 27.78, 144.0, 11.6, 5.0, 26.6, 13.89, true);
    const double expected = 144.0 * (11.6 * 1.04) / 1000.0;
    assert(std::abs(d - expected) < 1e-9 && d < 2.0);
  }

  // 15. VerifiedSyncIntegerHundredths: preserves v3 Base FPS continuity on verified integer boundaries.
  {
    assert(VerifiedSyncIntegerHundredths(true, true, 36, 108, 0, 1, 4.00f) == 400u);
    assert(VerifiedSyncIntegerHundredths(true, true, 48, 48, 1, 0, 2.04f) == 200u);
    assert(VerifiedSyncIntegerHundredths(true, true, 22, 110, 0, 0, 6.00f) == 600u);
    assert(VerifiedSyncIntegerHundredths(true, true, 36, 108, 2, 0, 4.00f) == 0u);  // > 1 straddle
    assert(VerifiedSyncIntegerHundredths(true, true, 40, 100, 0, 0, 3.50f) == 0u);  // fractional 3.50x
    assert(VerifiedSyncIntegerHundredths(true, true, 36, 108, 0, 0, 3.50f) == 0u);  // mismatched request
    assert(VerifiedSyncIntegerHundredths(false, true, 36, 108, 0, 0, 4.00f) == 0u); // inactive
  }

  // 16. ResolveReflexOptions & CeilRefreshPeriodUs: physical invariance + indirect pre-FG & ceil protection.
  {
    assert(CeilRefreshPeriodUs(120.0) == 8334u);
    assert(CeilRefreshPeriodUs(144.0) == 6945u);
    assert(CeilRefreshPeriodUs(100.0) == 10000u);
    assert(CeilRefreshPeriodUs(0.0) == 0u);

    // Physical display (indirect=false): exact V11r2 bit-for-bit behavior preserved.
    auto phys = ResolveReflexOptions(false, 144.0, 0, 0, 0, 0, 0, false);
    assert(phys.mode == 0u && phys.frame_limit_us == 0u && !phys.indirect_override);
    phys = ResolveReflexOptions(false, 144.0, 1, 0, 144, 0, 0, false);
    assert(phys.mode == 1u && phys.frame_limit_us == 0u && !phys.indirect_override);
    phys = ResolveReflexOptions(false, 144.0, 1, 6944, 144, 0, 0, false);
    assert(phys.mode == 1u && phys.frame_limit_us == 6944u && !phys.indirect_override);
    phys = ResolveReflexOptions(false, 144.0, 1, 0, 144, 0, 0, true);
    assert(phys.mode == 1u && phys.frame_limit_us == 6944u && !phys.indirect_override);

    // Indirect 120.00 Hz display (Galaxy Tab S9 Ultra):
    // 1) Pre-FG (game mode=0, limit=0, cap=0) -> eLowLatency (1) + ceil(1e6/120)=8334 us.
    auto ind = ResolveReflexOptions(true, 120.0, 0, 0, 0, 0, 0, false);
    assert(ind.mode == 1u && ind.frame_limit_us == 8334u && ind.indirect_override);

    // 2) FG ON frameLimitUs=0 pulse -> stays mode=1, 8334 us (never drops to uncapped 0).
    ind = ResolveReflexOptions(true, 120.0, 1, 0, 120, 0, 0, true);
    assert(ind.mode == 1u && ind.frame_limit_us == 8334u);

    // 3) FG ON with 144 FPS (6944 us) game limit on 120 Hz indirect -> capped to 8334 us (with or without cap).
    ind = ResolveReflexOptions(true, 120.0, 1, 6944, 0, 0, 0, false);
    assert(ind.mode == 1u && ind.frame_limit_us == 8334u && ind.indirect_override);
    ind = ResolveReflexOptions(true, 120.0, 1, 6944, 120, 0, 0, true);
    assert(ind.mode == 1u && ind.frame_limit_us == 8334u);

    // 4) Stricter game FPS cap (60 FPS = 16667 us) -> preserved, never lowered.
    ind = ResolveReflexOptions(true, 120.0, 1, 16667, 120, 0, 0, true);
    assert(ind.mode == 1u && ind.frame_limit_us == 16667u && !ind.indirect_override);

    // 5) Reflex Boost (mode=2) -> preserved as mode=2.
    ind = ResolveReflexOptions(true, 120.0, 2, 0, 120, 0, 0, true);
    assert(ind.mode == 2u && ind.frame_limit_us == 8334u);

    // 6) Queue pacer limit (20834 us at 2.5x) takes precedence over 8334 us.
    ind = ResolveReflexOptions(true, 120.0, 1, 8334, 120, 0, 20834, true);
    assert(ind.mode == 1u && ind.frame_limit_us == 20834u);
  }

  // 17. ActivePacerRatio & deadlock prevention on skipped frames + indirect RetainedDriverCap.
  {
    FixedRefreshQueuePacer pacer;
    // Simulate startup hitch setting a high pacer limit (e.g. 5.71x -> ~47584 us or 2.00x -> 16667 us).
    auto out = pacer.Observe(true, 120.0, 5.71, 1000.0);
    assert(out.active && out.limit_us == 47584u);

    // If OnSelect skips generation (output[0] == 0 -> delivered_slots == 1), ActivePacerRatio MUST report 1.0x
    // so FixedRefreshQueuePacer immediately releases back to 8334 us instead of deadlocking at 20.7/60 FPS.
    const double skipped_ratio = ActivePacerRatio(false, 5.71, 1u);
    assert(std::abs(skipped_ratio - 1.0) < 1e-9);
    out = pacer.Observe(true, 120.0, skipped_ratio, 700.0);
    assert(out.active && out.limit_us == 8334u);

    // Scheduled Sub-2x (1.35x, slots=1) -> paces smoothly at ceil(1.35 * 8333.333) = 11250 us.
    const double sub2_ratio = ActivePacerRatio(true, 1.35, 1u);
    assert(std::abs(sub2_ratio - 1.35) < 1e-9);
    out = pacer.Observe(true, 120.0, sub2_ratio, 700.0);
    assert(out.active && out.limit_us == 11250u);

    // Scheduled >= 2x (2.40x, slots=2) -> paces at 20000 us.
    const double multi_ratio = ActivePacerRatio(true, 2.40, 2u);
    assert(std::abs(multi_ratio - 2.40) < 1e-9);
    out = pacer.Observe(true, 120.0, multi_ratio, 700.0);
    assert(out.active && out.limit_us == 20000u);

    // Non-clamped stock delivery (generated_scheduled=false, delivered_slots=3) -> 3.0x.
    assert(std::abs(ActivePacerRatio(false, 0.0, 3u) - 3.0) < 1e-9);

    // Indirect RetainedDriverCap (120 Hz, below_refresh=false) absorbs 0 <-> 6944 pulses without re-probing,
    // while still invalidating on mode or stricter cap changes.
    RetainedDriverCap ind_cap;
    ind_cap.Save(0x10001, 120.0, 1, 6944, true, 120.0, 144, false);
    assert(ind_cap.Matches(0x10001, 120.0, 1, 0, true));
    assert(ind_cap.Matches(0x10001, 120.0, 1, 6944, true));
    assert(!ind_cap.Matches(0x10001, 120.0, 0, 6944, true));
    assert(!ind_cap.Matches(0x10001, 120.0, 2, 6944, true));
    assert(!ind_cap.Matches(0x10001, 120.0, 1, 16667, true));
  }

  // 18. ShouldRunIndirectFallbackSleep: FG-OFF fallback sleep on indirect displays without double-sleep.
  {
    // Physical display (indirect=false) -> always false.
    assert(!ShouldRunIndirectFallbackSleep(false, true, true, 0u, 1000u, 0u));
    // Background (foreground=false) -> false.
    assert(!ShouldRunIndirectFallbackSleep(true, false, true, 0u, 1000u, 0u));
    // Indirect Reflex not yet active -> false.
    assert(!ShouldRunIndirectFallbackSleep(true, true, false, 0u, 1000u, 0u));
    // Game Reflex ON (mode=1 or mode=2, e.g. FG ON) -> always false (no double-sleep).
    assert(!ShouldRunIndirectFallbackSleep(true, true, true, 1u, 1000u, 0u));
    assert(!ShouldRunIndirectFallbackSleep(true, true, true, 2u, 1000u, 0u));
    // Indirect FG OFF (mode=0) before first native sleep -> true.
    assert(ShouldRunIndirectFallbackSleep(true, true, true, 0u, 1000u, 0u));
    // Indirect FG OFF right after FG ON -> OFF transition (< 250 ms) -> false; after >= 250 ms -> true.
    assert(!ShouldRunIndirectFallbackSleep(true, true, true, 0u, 1150u, 1000u));
    assert(ShouldRunIndirectFallbackSleep(true, true, true, 0u, 1250u, 1000u));
  }

  // 19. Physical non-VRR ReflexSync drift & full-refresh throughput confirmation.
  {
    // Exact logged Physical TV 144 Hz VRR OFF periods & cadences accept; VRR ON rejects.
    for (double p : {12887.0, 13771.0, 13800.0, 13919.0}) {
      assert(IsReflexSyncPeriod(p, 2, 144.0));
    }
    assert(IsReflexSyncPeriod(19831.0, 3, 144.0));
    assert(IsReflexSyncPeriod(20867.0, 3, 144.0));
    assert(IsReflexSyncCadenceAligned(13.831, 2, 144.0));
    assert(IsReflexSyncCadenceAligned(13.889, 2, 144.0));
    // Helper ReflexSync source_ms sits up to ~1.05 ms below expected_ms; VRR ON sits above and must reject.
    assert(IsReflexSyncCadenceAligned(20.24, 3, 144.0));
    assert(!IsReflexSyncCadenceAligned(19.50, 3, 144.0));
    // Reject VRR ON 144 Hz (138.39 FPS -> 14452 us / 21678 us) & 120 Hz (115.8 FPS -> 17272 us).
    assert(!IsReflexSyncPeriod(14452.0, 2, 144.0));
    assert(!IsReflexSyncCadenceAligned(14.452, 2, 144.0));
    assert(!IsReflexSyncPeriod(21678.0, 3, 144.0));
    assert(!IsReflexSyncCadenceAligned(21.678, 3, 144.0));
    assert(!IsReflexSyncPeriod(17272.0, 2, 120.0));
    assert(!IsReflexSyncCadenceAligned(17.272, 2, 120.0));

    // Drifting ReflexSync AdjustUs across 16 frames at 2x 144 Hz confirms refresh cap despite > 4 us drift.
    DriverPacingInterval drift_dpi;
    const double samples[16] = {
        13919.0, 13880.0, 13840.0, 13800.0, 13771.0, 13650.0, 13500.0, 13350.0,
        13200.0, 13100.0, 12990.0, 12887.0, 12950.0, 13120.0, 13400.0, 13680.0};
    for (int i = 0; i < 16; ++i) {
      const double d = drift_dpi.Observe(144.0, samples[i], true, 0, 2);
      assert(d == 0.0);
      if (i < 15) assert(!drift_dpi.RefreshCapConfirmed());
    }
    assert(drift_dpi.RefreshCapConfirmed());

    // ObserveFullRefreshThroughput: logged physical TV VRR OFF trap (2.50x -> 144.0 FPS) confirms on window 3.
    DriverPacingInterval full_dpi;
    const ThroughputSample vrr_off_25x{2.50, 57.6, 144.0, 9.7, 7.66};
    assert(!full_dpi.ObserveFullRefreshThroughput(144.0, vrr_off_25x, true));
    assert(!full_dpi.ObserveFullRefreshThroughput(144.0, vrr_off_25x, true));
    assert(!full_dpi.RefreshCapConfirmed());
    assert(full_dpi.ObserveFullRefreshThroughput(144.0, vrr_off_25x, true));
    assert(full_dpi.RefreshCapConfirmed());

    // VRR ON 144 Hz (138.4 FPS) & 120 Hz (115.8 FPS) stay false across 10 windows.
    DriverPacingInterval vrr_144;
    const ThroughputSample vrr_on_144{2.50, 55.36, 138.4, 9.7, 8.36};
    for (int i = 0; i < 10; ++i) {
      assert(!vrr_144.ObserveFullRefreshThroughput(144.0, vrr_on_144, true));
    }
    assert(!vrr_144.RefreshCapConfirmed());

    DriverPacingInterval vrr_120;
    const ThroughputSample vrr_on_120{2.00, 57.9, 115.8, 9.5, 7.77};
    for (int i = 0; i < 10; ++i) {
      assert(!vrr_120.ObserveFullRefreshThroughput(120.0, vrr_on_120, true));
    }
    assert(!vrr_120.RefreshCapConfirmed());

    // Pure GPU-bound low wait stays false.
    DriverPacingInterval gpu_bound;
    const ThroughputSample gpu_only{2.50, 57.6, 144.0, 17.16, 0.20};
    for (int i = 0; i < 10; ++i) {
      assert(!gpu_bound.ObserveFullRefreshThroughput(144.0, gpu_only, true));
    }
    assert(!gpu_bound.RefreshCapConfirmed());
  }

  {
    // ClampUnblockedDesiredForActiveBand prevents 1x dropouts when Sub-2x is inactive.
    assert(std::abs(ClampUnblockedDesiredForActiveBand(2.00, 1.83, false) - 2.00) < 1e-6);
    assert(std::abs(ClampUnblockedDesiredForActiveBand(1.984, 1.85, false) - 1.984) < 1e-6);
    assert(std::abs(ClampUnblockedDesiredForActiveBand(3.20, 2.45, false) - 2.45) < 1e-6);
    assert(std::abs(ClampUnblockedDesiredForActiveBand(2.60, 1.60, false) - 2.00) < 1e-6);
    assert(std::abs(ClampUnblockedDesiredForActiveBand(1.55, 1.48, false) - 1.48) < 1e-6);
    assert(std::abs(ClampUnblockedDesiredForActiveBand(1.95, 1.60, true) - 1.60) < 1e-6);

    // ShouldDeferUnstableSub2 suppresses [1.92, 2.00) deferral under DfgClamp.
    assert(!ShouldDeferUnstableSub2(true, false, false, true, 1.984));
    assert(ShouldDeferUnstableSub2(true, false, false, true, 1.50));
    assert(ShouldDeferUnstableSub2(true, false, false, false, 1.984));
    assert(!ShouldDeferUnstableSub2(true, true, false, false, 1.50));

    // AllowAsyncPresentationRatio unlocks 1..6x when DfgClamp is ready.
    assert(!AllowAsyncPresentationRatio(true, 1.0f));
    assert(AllowAsyncPresentationRatio(true, 1.5f));
    assert(AllowAsyncPresentationRatio(true, 2.0f));
    assert(AllowAsyncPresentationRatio(true, 2.45f));
    assert(AllowAsyncPresentationRatio(true, 6.0f));
    assert(!AllowAsyncPresentationRatio(true, 6.1f));
    assert(AllowAsyncPresentationRatio(false, 2.12f));
    assert(!AllowAsyncPresentationRatio(false, 2.13f));
  }

  std::puts("dfg_clamp_policy assertions passed");
  return 0;
}
