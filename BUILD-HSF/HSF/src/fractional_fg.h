#pragma once

#include <cstdint>

namespace hsf::fractional {

struct Stats {
  float real_fps = 0, generated_fps = 0, submitted_fps = 0, multiplier = 0;
  float reconstructed_fps = 0, native_generated_fps = 0;
  float real_p95_ms = 0, budget_ceiling = 0;
  float pacing_target = 0, refresh = 0, native_period_ms = 0, requested_ratio = 0, driver_cap = 0;
  uint32_t target = 0, max_generated = 0;
  uint64_t phases = 0, rejected = 0, phase_mismatches = 0;
  uint64_t native_skips = 0, recovered_skips = 0;
  uint64_t recovery_trials = 0;
  uint32_t expected_count = 0, expected_index = 0, seen_count = 0, seen_index = 0, stock_count = 0;
  bool vendor_dynamic = false, active = false, measured = false, reflex_driven = false;
  bool render_recovery = false, completion_meter = false;
  bool sub2_latched = false;
  float sub2_cadence_ms = 0, sub2_reference_ms = 0, sub2_demand = 0;
  uint64_t sub2_plans = 0, sub2_real_only = 0;
  // Ported Standalone BundledSub2-r1 / V11r2 / TabletPCL-r4 diagnostics:
  bool dfg_clamp_active = false;
  uint32_t queue_pacer_us = 0;
  float queue_ms = -1.f, present_ms = -1.f, gpu_exec_ms = -1.f, work_ms = -1.f, reflex_sleep_ms = 0.f;
  bool monitor_indirect = false;
  float monitor_refresh_hz = 0.f;
  uint64_t fg_off_sleeps = 0;
  uint64_t clamp_clamped = 0, clamp_total = 0;
  uint32_t clamp_orig_max = 0, clamp_sent_max = 0, clamp_slots = 0, clamp_target = 0;
  bool sub2_probe_active = false;
  float desired_ratio = 0.f;
};

struct DisplayContext {
  bool indirect = false;
  double refresh_hz = 0.0;
  bool focused = false;
  bool changed = false;
  bool focus_lost = false;
};

struct ReflexDecision {
  uint32_t mode = 0;
  uint32_t frame_limit_us = 0;
  bool queue_pacer_active = false;
  bool indirect_override = false;
  bool indirect_sleep_needed = false;
};

struct ReflexPacerSample {
  uint32_t valid_frames = 0;
  uint64_t queue_sum_us = 0;
  uint64_t present_sum_us = 0;
  uint64_t gpu_exec_sum_us = 0;
  uint32_t gpu_exec_count = 0;
  uint64_t cpu_work_sum_us = 0;
};

void Configure(uint32_t target, bool vendor_dynamic, bool reset, bool density_only = false);
uint32_t EffectiveTarget(uint32_t requested);
void NoteVerifiedFullPair(float target, float real, float submitted);
bool RecheckInferredCapOnIncrease(uint32_t previous, uint32_t requested);
void PublishDynamicInteger(uint64_t real, uint64_t generated, float base, bool dynamic);
void PublishApexOverlay(uint32_t mult, float base_fps, bool dynamic);
void SetStartupReference(uint32_t target, double base, double now_ms);
void BeforePresent(bool usable, double now_ms, void (*log)(const char*));
void AfterPresent(double now_ms, unsigned submitted, bool valid, double sync_ms, double source_ms = 0.0);
void Stop(bool exiting, void (*log)(const char*));
Stats Read();

// Standalone BundledSub2-r1 / TabletPCL-r4 integration bridges for ReShade sl_bring:
DisplayContext UpdateDisplayContext(void* window, void* monitor, bool focused, double now_ms, void (*log)(const char*));
void EnsureProviders(void (*log)(const char*));
bool DfgClampHooksReady();
void NotifyReflexConfig(uint32_t mode, uint32_t limit_us, bool known);
ReflexDecision ResolveBringReflex(uint32_t requested_mode, uint32_t requested_cap_fps, bool fg_active, uint32_t legacy_cadence_us);
bool UpdateQueuePacer(const ReflexPacerSample& sample, double sleep_ms, void (*log)(const char*));
uint32_t QueuePacerPollStride();
void NoteIndirectFallbackSleep(void (*log)(const char*));
uint64_t CalculatePresentQueueUs(uint64_t sim_end, uint64_t submit_start, uint64_t submit_end,
                                 uint64_t present_start, uint64_t present_end);
bool ShouldIndirectDisplaySleep(bool indirect, bool foreground, bool indirect_reflex,
                                uint32_t requested_mode, uint64_t now_tick_ms,
                                uint64_t last_native_sleep_tick_ms);
DisplayContext QueryMonitorInfo(void* monitor);
bool NonVrrActive();

}  // namespace hsf::fractional
