#include "fractional_fg.h"
#include "hook_patch.h"
#include "generation_budget.h"
#include "sub2_history.h"
#include "sub2_pacing_probe.h"
#include "sub2_activation.h"
#include "reflex_report.h"
#include "pacing_policy.h"
#include "overlay_integer_meter.h"
#include "refocus_recovery.h"
#include "native_pacing_evidence.h"
#include "dfg_clamp_policy.h"
#include "candidate_bicubic.h"

#include <windows.h>
#include <bcrypt.h>
#include <psapi.h>

#include <sl.h>
#include <sl_consts.h>
#include <sl_core_api.h>
#include <sl_dlss_g.h>
#include <sl_pcl.h>
#include <sl_reflex.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <iterator>
#include <mutex>
#include <string>
#include <vector>

#include <evntrace.h>
#include <TraceLoggingProvider.h>

TRACELOGGING_DEFINE_PROVIDER(g_hsf_real_present_provider, "HSF.RealPresent",
    (0xf076e05a,0x306e,0x47c3,0x94,0x50,0x7c,0xaa,0x38,0x85,0xcc,0x5f));

namespace hsf::sub2 {

void RegisterPresentIdentity() { TraceLoggingRegister(g_hsf_real_present_provider); }
void UnregisterPresentIdentity() { TraceLoggingUnregister(g_hsf_real_present_provider); }
bool CapturePresentIdentity() {
  return TraceLoggingProviderEnabled(g_hsf_real_present_provider, TRACE_LEVEL_INFORMATION, 0);
}
void MarkRealPresent(uint64_t start,uint64_t end) {
  TraceLoggingWrite(g_hsf_real_present_provider,"RealSubmission",
      TraceLoggingLevel(TRACE_LEVEL_INFORMATION),
      TraceLoggingUInt64(start,"StartQpc"), TraceLoggingUInt64(end,"EndQpc"));
}

} // namespace hsf::sub2

namespace hsf::fractional {
namespace {

using Select = void (*)(void*, uint32_t*);
using Compute = uint32_t (*)(void*, uint8_t);
using NativePresent = uint8_t (*)(void*, uint32_t, uint32_t, uint32_t);

struct Image {
  const wchar_t* name;
  const char* sha256;
  uintptr_t offset;
};

constexpr Image plugin{L"sl.dlss_g.dll", "3ed9538df724993bea8a050195a6a78b9c8c8a566d5b05ade477aab3c390e90f", 0x464b0};
constexpr Image providers[] = {
    {L"160_E658700.bin", "cadee1aa6db3907babdc3285da2aebc4553d92b89c38ba3eae8abd8bba1bea72", 0x62690},
    {L"nvngx_dlssg.dll", "cadee1aa6db3907babdc3285da2aebc4553d92b89c38ba3eae8abd8bba1bea72", 0x62690},
    {L"nvngx_dlssg.dll", "8d59d49b36410dd6b62fef2503a5871d347415bd85d943fa0848563a95dd50c7", 0x62670},
};
constexpr uint8_t select_entry[] = {0x48, 0x8b, 0xc4, 0x53, 0x57, 0x48, 0x81, 0xec, 0x88, 0, 0, 0};
constexpr uint8_t compute_entry[] = {0x48, 0x89, 0x5c, 0x24, 0x10, 0x48, 0x89, 0x74, 0x24, 0x18, 0x57, 0x48, 0x83, 0xec, 0x30};
constexpr uint8_t present_entry[] = {0x48, 0x89, 0x5c, 0x24, 0x20, 0x55, 0x56, 0x57, 0x41, 0x54};

struct Pair {
  uint32_t count = 0;
  std::array<float, 5> phases{};
  bool changed_phase = false;
};

std::mutex lock;
hookpatch::HookSet hooks;
Select select_original = nullptr;
Compute compute_original[2]{};
NativePresent present_original = nullptr;
PFun_slDLSSGSetOptions* options_original = nullptr;
PFun_slDLSSGGetState* state_original = nullptr;
PFun_slReflexSetOptions* reflex_options_original = nullptr;
PFun_slReflexSleep* reflex_sleep_original = nullptr;
PFun_slPCLSetMarker* pcl_set_marker_original = nullptr;
std::atomic<PFun_slReflexGetState*> reflex_state{nullptr};
std::atomic<uint32_t> reflex_frame_id{0}, real_cadence_limit{0}, paired_native_target{0};
std::atomic<uint32_t> queue_pacer_limit{0}, current_monitor_refresh_mhz{0}, snapped_integer_mult{0};
std::atomic<bool> vrr_follower_active{false};
std::atomic<uint32_t> indirect_fallback_frame_id{0};
std::atomic<uint64_t> last_native_sleep_tick_ms{0}, indirect_fallback_sleeps{0};
std::atomic<bool> have_native_sleep{false}, non_vrr_clamp_active{false};
std::atomic<bool> current_monitor_indirect{false}, current_foreground{false}, indirect_reflex_active{false};
std::mutex options_lock;
sl::DLSSGOptions game_fg_options{};
sl::ReflexOptions game_reflex_options{};
sl::ReflexMode applied_reflex_mode = sl::ReflexMode::eOff;
uint32_t game_viewport = 0, applied_reflex_limit = 0;
std::atomic<bool> inferred_reflex_cap_applied{false};
float applied_fg_target = 0;
bool have_fg_options = false, have_reflex_options = false;
std::atomic<uint32_t> effective_native_target{0};
std::atomic<bool> inferred_native_target{false};
std::atomic<float> game_dynamic_target{0};
std::atomic<uint64_t> reflex_config_epoch{0};
std::atomic<uint32_t> game_reflex_mode_atomic{0}, game_reflex_limit_atomic{0};
std::atomic<bool> game_reflex_known_atomic{false};
void (*native_log)(const char*) = nullptr;
std::atomic<uint32_t> native_mode{UINT32_MAX};
std::atomic<bool> fixed_integer{false};
std::atomic<uint64_t> native_presented{0}, native_state_samples{0}, selected_groups{0};
std::atomic<uint64_t> native_evaluations{0};
#ifdef NATIVE_PROVIDER_PROBE
std::atomic<uint64_t> probe_calls[2]{};
std::atomic<uint64_t> probe_counts[2][6]{};
std::atomic<bool> probe_stack_recorded[2]{};
void (*probe_log)(const char*) = nullptr;

void LogProviderStack(size_t provider) {
  void* frames[24]{};
  const auto count = CaptureStackBackTrace(1, static_cast<DWORD>(std::size(frames)), frames, nullptr);
  probe_log(provider == 0 ? "Bundled provider evaluation stack" : "Cached provider evaluation stack");
  for (USHORT i = 0; i < count; ++i) {
    HMODULE module = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT | GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS,
                            reinterpret_cast<LPCWSTR>(frames[i]), &module)) continue;
    char path[1024]{};
    if (!GetModuleFileNameA(module, path, static_cast<DWORD>(std::size(path)))) continue;
    char line[1100];
    std::snprintf(line, sizeof(line), "  %u %s+0x%llx", i, path,
                  static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(frames[i]) -
                                                  reinterpret_cast<uintptr_t>(module)));
    probe_log(line);
  }
}
#endif
thread_local bool inside_native_present = false, selected_this_present = false;
thread_local double native_reflex_wait_ms = 0, delivered_ratio_this_present = 1.0;
std::atomic<bool> reflex_sleep_observed{false};
std::atomic<uint64_t> reflex_sleep_accum_us{0}, sync_integer_tick{0};
HMODULE provider_modules[2]{}, plugin_module = nullptr;
std::array<Pair, 8> pending{};
struct FramePhases {
  void* owner=nullptr;
  uint64_t id=0;
  Pair pair{};
  uint32_t next=1;
};
std::array<FramePhases,128> keyed_phases{};
uint32_t resume_sub2_target = 0;
Sub2PacingProbe sub2_probe;
size_t head = 0, queued = 0;
uint32_t next_index = 1;
void* selector_owner = nullptr;
Stats stats;
std::atomic<bool> installed{false}, refused{false}, bundled_plugin_rejected{false};
HMODULE rejected_bundled_provider = nullptr;
std::atomic<bool> saw_supported_compute{false}, verified_provider_ready{false};
bool armed = false;
double next_check = 0, now = 0, resume_at = 0, last_real = 0, smooth_ms = 0;
double slot_error = 0, ratio = 0, window_start = 0, last_phase = 0;
double last_measurement = 0;
uint32_t real = 0, generated = 0;
RenderCadence cadence;
RecentCadence recent_cadence;
Sub2Activation sub2_activation;
DriverPacingInterval driver_pacing;
double cap_refresh = 0;
InferredDriverCap confirmed_driver_cap;
RetainedDriverCap retained_cap;
uintptr_t current_monitor = 0;
uint64_t seen_reflex_config_epoch = 0;
StartupPairGuard startup_pair;
RefocusRecovery refocus_recovery;
bool previous_foreground=false;
bool window_valid = true;
DfgClampProbeTracker dfg_probe;
FixedRefreshQueuePacer queue_pacer;
VrrIntegerFollower vrr_follower;
bool ReadVrrFollowerToggle(double /*now_ms*/) { return true; }
bool refresh_cap_restored = false;
bool dfg_clamp_engaged = false;
double last_present_queue_ms = -1.0, last_present_call_ms = -1.0;
double last_gpu_exec_ms = -1.0, last_work_period_ms = -1.0, smooth_reflex_sleep_ms = 0.0;
bool pacer_cursor_seeded = false;
uint64_t pacer_last_reflex_frame = 0;
uint32_t pacer_poll_counter = 0;
double last_desired_diag = 0.0;
bool last_sub2_latched_diag = false;
bool last_sub2_probe_diag = false;
std::array<uint32_t, 7> completed_counts{}, reported_counts{};
uint32_t changed_groups = 0;
struct MeterMapping {
  HANDLE handle = nullptr;
  volatile LONG64* view = nullptr;

  void Publish(const wchar_t* format, uint64_t sample) {
    if (sample && !view) {
      wchar_t name[64];
      std::swprintf(name, std::size(name), format, GetCurrentProcessId());
      handle = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, sizeof(LONG64), name);
      if (!handle) return;
      view = static_cast<volatile LONG64*>(MapViewOfFile(handle, FILE_MAP_WRITE, 0, 0, sizeof(LONG64)));
      if (!view) {
        CloseHandle(handle);
        handle = nullptr;
      }
    }
    if (view) InterlockedExchange64(view, static_cast<LONG64>(sample));
  }

  void Close() {
    if (!view) return;
    UnmapViewOfFile(const_cast<LONG64*>(view));
    CloseHandle(handle);
    view = nullptr;
    handle = nullptr;
  }
};
MeterMapping ratio_meter, rate_meter, integer_meter;
GenerationBudget budget;
RenderPacingRecovery render_recovery;
ProvenPacingPoint proven_pacing;
ThroughputSample last_throughput;
double budget_start = 0, budget_time = 0, budget_work = 0, budget_wait = 0, budget_ratios = 0;
uint32_t budget_real = 0, budget_output = 0;
sub2::Counts sub2_latest, sub2_window;
double sub2_window_started = 0;
uint64_t sub2_native_generated = 0, sub2_native_reports = 0;

void ClearBudgetWindow() {
  budget_start = budget_time = budget_work = budget_wait = budget_ratios = 0;
  budget_real = budget_output = 0;
}

void SampleBudget(double now_ms, double gap, unsigned submitted, bool valid, double sync_ms,
                  unsigned completed_real = 1, bool native_sub2 = false) {
  if (!armed || ratio < (native_sub2 ? 1 : 2) || !valid ||
      (!native_sub2 && (submitted < 1 || submitted > 6)) || gap <= 0 || gap >= 125) {
    ClearBudgetWindow();
    return;
  }
  if (budget_real == 0) budget_start = now_ms - gap;
  const double wait = std::clamp(sync_ms, 0.0, gap);
  budget_time += gap;
  budget_wait += wait;
  budget_work += gap - wait;
  budget_ratios += ratio * completed_real;
  budget_real += completed_real;
  budget_output += submitted;
  if (now_ms - budget_start < 350 || budget_real < 6) return;
  last_throughput = {budget_ratios / budget_real, 1000 * budget_real / budget_time,
                    1000 * budget_output / budget_time, budget_work / budget_real,
                    budget_wait / budget_real};
  if (snapped_integer_mult.load(std::memory_order_relaxed) == 0u) {
    budget.Observe(last_throughput, stats.pacing_target);
  } else if (budget.Limited()) {
    budget.Reset();
  }
  if (!inferred_reflex_cap_applied.load(std::memory_order_relaxed) && !dfg_clamp_engaged &&
      !confirmed_driver_cap.Value() && !refresh_cap_restored &&
      !driver_pacing.RefreshCapConfirmed() && stats.reflex_driven && stats.refresh >= 20.0) {
    driver_pacing.ObserveFullRefreshThroughput(stats.refresh, last_throughput, stats.reflex_driven);
  }
  if (DfgClampHonored(dfg_clamp_engaged, stats.stock_count)) {
    proven_pacing.Reset();
    render_recovery = {};
  } else {
    proven_pacing.Observe(last_throughput, stats.pacing_target, stats.reflex_driven);
    render_recovery.Observe(last_throughput, stats.pacing_target, stats.reflex_driven);
  }
  stats.budget_ceiling = static_cast<float>(budget.Ceiling());
  if (!stats.render_recovery && render_recovery.Active()) ++stats.recovery_trials;
  stats.render_recovery = render_recovery.Active();
  ClearBudgetWindow();
}
std::array<float, 256> gaps{};
size_t gap_count = 0;

void PublishFractionalMeter(uint32_t hundredths, float real_fps = 0) {
  const uint64_t tick = GetTickCount64();
  ratio_meter.Publish(L"Local\\NativeFractionalDLSSG.Verified.v1.%lu", hundredths ? (tick << 16) | hundredths : 0);
  // Keep the real-frame rate and multiplier from one verified window in one atomic sample.
  const auto tenths = std::isfinite(real_fps) && real_fps > 0 && real_fps < 6553.f ?
      static_cast<uint64_t>(std::lround(real_fps * 10)) : 0;
  const uint64_t sample = hundredths && tenths ? (tick << 32) | (tenths << 16) | hundredths : 0;
  rate_meter.Publish(L"Local\\NativeFractionalDLSSG.Verified.v2.%lu", sample);
}

void PublishSyncIntegerMeter(uint32_t hundredths, float real_fps) {
  const uint64_t tick = GetTickCount64();
  const auto tenths = std::isfinite(real_fps) && real_fps > 0 && real_fps < 6553.f ?
      static_cast<uint64_t>(std::lround(real_fps * 10)) : 0;
  const uint64_t sample = hundredths && tenths ? (tick << 32) | (tenths << 16) | hundredths : 0;
  if (sample) {
    sync_integer_tick.store(tick, std::memory_order_relaxed);
    integer_meter.Publish(kOverlayIntegerMapping, sample);
  } else if (sync_integer_tick.exchange(0, std::memory_order_relaxed) != 0) {
    integer_meter.Publish(kOverlayIntegerMapping, 0);
  }
}

void ClearMeterWindow() {
  completed_counts = {};
  reported_counts = {};
  changed_groups = 0;
}

void InvalidateMeter() {
  ClearMeterWindow();
  PublishFractionalMeter(0);
  PublishSyncIntegerMeter(0, 0);
}

void SummarizeMeterWindow(uint32_t& matched_sizes, uint32_t& extra_completed, uint32_t& extra_reported) {
  matched_sizes = extra_completed = extra_reported = 0;
  for (size_t size = 1; size < completed_counts.size(); ++size) {
    const uint32_t matched = std::min(completed_counts[size], reported_counts[size]);
    if (matched) ++matched_sizes;
    extra_completed += completed_counts[size] - matched;
    extra_reported += reported_counts[size] - matched;
  }
}

uint32_t VerifiedHundredths() {
  if (!stats.active || !window_valid || !real || changed_groups < 2) return 0;
  uint32_t matched_sizes = 0, extra_completed = 0, extra_reported = 0;
  SummarizeMeterWindow(matched_sizes, extra_completed, extra_reported);
  // A worker may complete one group across a measurement boundary.
  if (matched_sizes < 2 || extra_completed > 1 || extra_reported > 1) return 0;
  const auto hundredths = 100 + (100 * generated + real / 2) / real;
  return hundredths % 100 ? hundredths : 0;
}

uint32_t VerifiedWindowInteger() {
  uint32_t matched_sizes = 0, extra_completed = 0, extra_reported = 0;
  SummarizeMeterWindow(matched_sizes, extra_completed, extra_reported);
  return VerifiedSyncIntegerHundredths(stats.active, window_valid, real, generated,
                                       extra_completed, extra_reported, stats.requested_ratio);
}

bool SampleSub2(double now_ms,double gap,unsigned native_count,bool valid,double sync_ms) {
  const auto current=sub2::Read();
  if (!current.active) {
    if (sub2_latest.active) {
      sub2_latest={};
      stats.measured=false;
      window_start=0;
      ClearBudgetWindow();
      InvalidateMeter();
    }
    return false;
  }
  if (!sub2_latest.active || current.epoch!=sub2_latest.epoch) {
    sub2_latest=sub2_window=current;
    sub2_window_started=now_ms;
    sub2_native_generated=sub2_native_reports=0;
    real=generated=0;
    window_start=0;
    stats.measured=false;
    ClearBudgetWindow();
    InvalidateMeter();
    return true;
  }
  const auto actual_real=static_cast<unsigned>(current.real-sub2_latest.real);
  const auto actual_generated=static_cast<unsigned>(current.generated-sub2_latest.generated);
  SampleBudget(now_ms,gap,actual_real+actual_generated,current.rejected==sub2_latest.rejected,
               sync_ms,actual_real,true);
  if (current.phase_changes != sub2_latest.phase_changes) last_phase = now_ms;
  stats.phases+=current.phase_changes-sub2_latest.phase_changes;
  sub2_latest=current;
  if (valid && native_count>0) {
    ++sub2_native_reports;
    sub2_native_generated+=native_count-1;
  }
  stats.active = armed && last_phase > 0 && now_ms - last_phase < 1100;
  const double elapsed=now_ms-sub2_window_started;
  if (elapsed<1000) return true;
  const auto submitted_real=current.real-sub2_window.real;
  const auto submitted_generated=current.generated-sub2_window.generated;
  if (submitted_real && current.rejected==sub2_window.rejected) {
    stats.real_fps=static_cast<float>(1000*submitted_real/elapsed);
    stats.generated_fps=static_cast<float>(1000*submitted_generated/elapsed);
    stats.submitted_fps=stats.real_fps+stats.generated_fps;
    stats.multiplier=1.f+static_cast<float>(submitted_generated)/submitted_real;
    stats.reconstructed_fps=static_cast<float>(1000*(current.reconstructed-sub2_window.reconstructed)/elapsed);
    stats.native_generated_fps=sub2_native_reports ? static_cast<float>(1000*sub2_native_generated/elapsed) : -1.f;
    stats.measured=true;
    last_measurement=now_ms;
    sub2_probe.Observe(stats.real_fps, stats.submitted_fps, now_ms);
    const auto hundredths=100+static_cast<uint32_t>((100*submitted_generated+submitted_real/2)/submitted_real);
    if (stats.active && current.phase_changes-sub2_window.phase_changes>=2 && (hundredths%100)!=0) {
      PublishFractionalMeter(hundredths, stats.real_fps);
      PublishSyncIntegerMeter(0, 0);
    } else if (stats.active && hundredths==200 && std::abs(stats.requested_ratio-2.0f)<=0.08f) {
      PublishFractionalMeter(0);
      PublishSyncIntegerMeter(200, stats.real_fps);
    } else {
      PublishFractionalMeter(0);
      PublishSyncIntegerMeter(0, 0);
    }
  } else {
    stats.measured=false;
    PublishFractionalMeter(0);
    PublishSyncIntegerMeter(0, 0);
  }
  if (gap_count) {
    auto percentile=gaps.begin()+gap_count*95/100;
    std::nth_element(gaps.begin(),percentile,gaps.begin()+gap_count);
    stats.real_p95_ms=*percentile;
    gap_count=0;
  }
  sub2_window=current;
  sub2_window_started=now_ms;
  sub2_native_generated=sub2_native_reports=0;
  return true;
}

void ClearPairs() {
  sub2::EndMeasurement();
  sub2_probe.Reset();
  InvalidateMeter();
  head = queued = 0;
  next_index = 1;
  if (selector_owner && sub2::Available()) keyed_phases = {};
  selector_owner = nullptr;
  slot_error = ratio = last_phase = 0;
  stats.active = false;
}

void ResetQueuePacerLocked() {
  queue_pacer.Reset();
  queue_pacer_limit.store(0, std::memory_order_relaxed);
  non_vrr_clamp_active.store(false, std::memory_order_relaxed);
  snapped_integer_mult.store(0, std::memory_order_relaxed);
  vrr_follower.Reset();
  vrr_follower_active.store(false, std::memory_order_relaxed);
  last_present_queue_ms = -1.0;
  last_present_call_ms = -1.0;
  last_gpu_exec_ms = -1.0;
  last_work_period_ms = -1.0;
  smooth_reflex_sleep_ms = 0.0;
  pacer_cursor_seeded = false;
  pacer_poll_counter = 0;
}

void SetDfgClampState(bool enable, DfgClampProbeTracker::Decision decision,
                      uint32_t cap, uint32_t probe_frames) {
  sub2::SetDfgMaxClamp(enable);
  if (enable == dfg_clamp_engaged) return;
  dfg_clamp_engaged = enable;
  if (!enable) ResetQueuePacerLocked();
  proven_pacing.Reset();
  render_recovery = {};
  stats.render_recovery = false;
  if (!native_log) return;
  if (enable) {
    char message[160];
    if (decision == DfgClampProbeTracker::Decision::confirmed_refresh) {
      std::snprintf(message, sizeof(message),
                    "DfgClamp engaged (confirmed refresh cap %u, probe frames %u).",
                    cap, probe_frames);
    } else if (decision == DfgClampProbeTracker::Decision::fallback_lock) {
      std::snprintf(message, sizeof(message),
                    "DfgClamp engaged (fallback after lock, cap 0, probe frames %u).",
                    probe_frames);
    } else {
      std::snprintf(message, sizeof(message),
                    "DfgClamp engaged (confirmed cap %u, probe frames %u).",
                    cap, probe_frames);
    }
    native_log(message);
  } else {
    native_log("DfgClamp released.");
  }
}

void Reject() {
  ++stats.rejected;
  ClearPairs();
  cadence.Reset();
  recent_cadence.Reset();
  resume_at = now + 500;
}

bool MatchesHash(HMODULE module, const char* expected) {
  wchar_t path[32768]{};
  const DWORD length = GetModuleFileNameW(module, path, static_cast<DWORD>(std::size(path)));
  if (!length || length >= std::size(path)) return false;
  HANDLE file = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                            FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
  if (file == INVALID_HANDLE_VALUE) return false;
  BCRYPT_ALG_HANDLE algorithm = nullptr;
  BCRYPT_HASH_HANDLE hash = nullptr;
  bool ok = BCryptOpenAlgorithmProvider(&algorithm, BCRYPT_SHA256_ALGORITHM, nullptr, 0) >= 0 &&
            BCryptCreateHash(algorithm, &hash, nullptr, 0, nullptr, 0, 0) >= 0;
  uint8_t bytes[16384], digest[32]{};
  DWORD got = 0;
  while (ok) {
    ok = ReadFile(file, bytes, sizeof(bytes), &got, nullptr) != FALSE;
    if (!ok || got == 0) break;
    ok = BCryptHashData(hash, bytes, got, 0) >= 0;
  }
  ok = ok && BCryptFinishHash(hash, digest, sizeof(digest), 0) >= 0;
  if (hash) BCryptDestroyHash(hash);
  if (algorithm) BCryptCloseAlgorithmProvider(algorithm, 0);
  CloseHandle(file);
  const char hex[] = "0123456789abcdef";
  for (size_t i = 0; ok && i < sizeof(digest); ++i)
    ok = expected[i * 2] == hex[digest[i] >> 4] && expected[i * 2 + 1] == hex[digest[i] & 15];
  return ok;
}

void OnSelect(void* context, uint32_t* output) {
  sub2::BeginSelection();
  select_original(context, output);
  if (!inside_native_present || !output || fixed_integer.load()) return;
  // Fields of the pinned Streamline selector's argument block. Keep the
  // vendor's Reflex ownership, limiter settings and timing fields intact.
  float vendor_target = 0, refresh = 0;
  uint64_t native_period_us = 0;
  std::memcpy(&vendor_target, output + 12, sizeof(vendor_target));
  std::memcpy(&native_period_us, output + 14, sizeof(native_period_us));
  std::memcpy(&refresh, output + 18, sizeof(refresh));
  // A legacy eOn game can enter this selector via the driver's Dynamic
  // override. A fixed eOn request was already excluded above.
  selected_this_present = true;
  delivered_ratio_this_present = ActivePacerRatio(false, 0.0, output[0] + 1u);
  ++selected_groups;
  const float game_target = game_dynamic_target.load();
  const float requested = game_target > 0 ? game_target : vendor_target;
  if (std::isfinite(requested) && requested >= 1 && requested <= 1000)
    Configure(static_cast<uint32_t>(std::ceil(requested)), true, false);
  std::lock_guard guard(lock);
  const bool compute_ready = saw_supported_compute.load(std::memory_order_acquire) ||
                             verified_provider_ready.load(std::memory_order_acquire);
  if (!armed || !compute_ready) return;
  if (sub2::Available()) sub2::BindSubmissionOwner(context);
  if (sub2::Available() && resume_sub2_target == stats.target && now < resume_at) {
    output[0] = output[1] = 0;
    output[2] = static_cast<uint8_t>(output[7]) == 0 ? 1u : 0u;
    delivered_ratio_this_present = 1.0;
    return;
  }
  if (now < resume_at || smooth_ms <= 0) return;
  const bool clamp_was_active = dfg_clamp_engaged;
  const uint64_t r_epoch = reflex_config_epoch.load(std::memory_order_acquire);
  const uint32_t r_mode = game_reflex_mode_atomic.load(std::memory_order_relaxed);
  const uint32_t r_limit = game_reflex_limit_atomic.load(std::memory_order_relaxed);
  const bool r_known = game_reflex_known_atomic.load(std::memory_order_relaxed);
  if (r_epoch != seen_reflex_config_epoch) {
    seen_reflex_config_epoch = r_epoch;
    if (!retained_cap.MatchesReflex(r_mode, r_limit, r_known)) {
      const bool had_active_cap = confirmed_driver_cap.Value() != 0 || refresh_cap_restored ||
                                  driver_pacing.RefreshCapConfirmed() || dfg_clamp_engaged;
      confirmed_driver_cap.Reset();
      refresh_cap_restored = false;
      driver_pacing.Reset();
      proven_pacing.Reset();
      stats.driver_cap = 0;
      dfg_probe.Reset();
      ResetQueuePacerLocked();
      SetDfgClampState(false, DfgClampProbeTracker::Decision::probing, 0, 0);
      if (had_active_cap && native_log)
        native_log("DfgClamp: Reflex configuration changed; re-probing native cap.");
    }
  }
  const auto maximum = std::min(output[17], 5u);
  stats.max_generated = maximum;
  stats.reflex_driven = static_cast<uint8_t>(output[20]) != 0;
  const auto native_slots = std::min(output[0], maximum) + 1;
  const double last_period = last_throughput.work_ms + last_throughput.wait_ms;
  const bool steady = cadence.Stable();
  const bool matching_group = steady && std::abs(native_period_us / 1000.0 - cadence.Period()) < .30;
  const bool paced_group = matching_group && last_period > 0 && last_throughput.wait_ms >= .60 * last_period;
  const bool monitor_indirect = current_monitor_indirect.load(std::memory_order_relaxed);
  const bool refresh_cap_confirmed = refresh_cap_restored || driver_pacing.RefreshCapConfirmed() || monitor_indirect;
  if (std::isfinite(refresh) && refresh >= 20 && refresh <= 1000) {
    if ((cap_refresh > 0 && std::abs(cap_refresh - refresh) > .5) || retained_cap.InvalidatedByDisplay(current_monitor, refresh)) {
      const bool had_retained = retained_cap.Valid();
      retained_cap.Reset();
      confirmed_driver_cap.Reset();
      refresh_cap_restored = false;
      driver_pacing.Reset();
      proven_pacing.Reset();
      stats.driver_cap=0;
      dfg_probe.Reset();
      ResetQueuePacerLocked();
      SetDfgClampState(false, DfgClampProbeTracker::Decision::probing, 0, 0);
      if (had_retained && native_log) native_log("DfgClamp: display or refresh changed; re-probing native cap.");
    }
    cap_refresh=refresh;
    if (!confirmed_driver_cap.Value() && !refresh_cap_restored && !driver_pacing.RefreshCapConfirmed() &&
        stats.reflex_driven && retained_cap.Matches(current_monitor, refresh, r_mode, r_limit, r_known)) {
      if (retained_cap.BelowRefresh()) {
        confirmed_driver_cap.Observe(retained_cap.CapFps(), retained_cap.ObservedDensity());
        stats.driver_cap = static_cast<float>(retained_cap.CapFps());
        if (native_log) {
          char msg[160];
          std::snprintf(msg, sizeof(msg),
                        "DfgClamp: restored confirmed native cap %.2f FPS (refresh %.2f Hz).",
                        retained_cap.CapFps(), refresh);
          native_log(msg);
        }
      } else {
        refresh_cap_restored = true;
        if (native_log) {
          char msg[160];
          std::snprintf(msg, sizeof(msg),
                        "DfgClamp: restored confirmed refresh cap %.2f Hz.",
                        refresh);
          native_log(msg);
        }
      }
    }
    const bool recent_matching_group = recent_cadence.Ready() &&
        std::abs(native_period_us / 1000.0 - recent_cadence.Period()) < .30;
    const bool probe_matching_group = matching_group ||
        (!confirmed_driver_cap.Value() && !refresh_cap_restored && !driver_pacing.RefreshCapConfirmed() &&
         !clamp_was_active && native_slots >= 2 && recent_matching_group);
    const bool reflex_sync_group = !confirmed_driver_cap.Value() && !refresh_cap_restored &&
        !driver_pacing.RefreshCapConfirmed() && !clamp_was_active &&
        native_slots >= 2 && recent_cadence.Ready() &&
        IsReflexSyncPeriod(static_cast<double>(native_period_us), native_slots, refresh) &&
        IsReflexSyncCadenceAligned(recent_cadence.Period(), native_slots, refresh);
    if (!inferred_reflex_cap_applied.load(std::memory_order_relaxed) && !clamp_was_active &&
        !confirmed_driver_cap.Value() && !refresh_cap_restored && !driver_pacing.RefreshCapConfirmed()) {
      stats.driver_cap = static_cast<float>(driver_pacing.Observe(
          refresh, static_cast<double>(native_period_us), stats.reflex_driven,
          paced_group ? native_slots : 0,
          (probe_matching_group || reflex_sync_group) ? native_slots : 0));
      if (stats.driver_cap >= 1 && stats.driver_cap <= refresh)
        confirmed_driver_cap.Observe(stats.driver_cap, stats.target);
    }
    if (stats.reflex_driven && current_monitor != 0) {
      if (confirmed_driver_cap.Value() != 0 && stats.driver_cap >= 1 && stats.driver_cap <= refresh) {
        retained_cap.Save(current_monitor, refresh, r_mode, r_limit, r_known,
                          stats.driver_cap, stats.target, true);
      } else if (driver_pacing.RefreshCapConfirmed() || (monitor_indirect && !retained_cap.Valid())) {
        retained_cap.Save(current_monitor, refresh, r_mode, r_limit, r_known,
                          refresh, stats.target, false);
      }
    }
  }
  const auto inferred_cap=confirmed_driver_cap.Value();
  const auto limit=inferred_cap ? inferred_cap : static_cast<uint32_t>(std::lround(cap_refresh));
  const auto effective=limit ? std::min(stats.target,limit) : stats.target;
  effective_native_target=limit ? effective : 0;
  inferred_native_target=inferred_cap!=0;
  const auto target = static_cast<float>(PacingTarget(effective, vendor_target, refresh));
  if (std::abs(target - stats.pacing_target) > .5f) {
    proven_pacing.Reset();
    budget.Reset();
    ClearBudgetWindow();
    stats.budget_ceiling = 0;
  }
  stats.pacing_target = target;
  stats.refresh = refresh;
  stats.native_period_ms = static_cast<float>(native_period_us) / 1000.f;
  stats.stock_count = output[0];
  if (target <= 0 || maximum == 0) {
    dfg_probe.Reset();
    SetDfgClampState(false, DfgClampProbeTracker::Decision::probing, 0, 0);
    sub2::EndMeasurement();
    return;
  }
  const bool wait_bound = last_period > 0 && last_throughput.wait_ms >= .60 * last_period;
  if (sub2::Available() && armed && !fixed_integer.load() && stats.reflex_driven) {
    if (dfg_clamp_engaged) {
      sub2::SetDfgMaxClamp(true);
    } else {
      const auto decision = dfg_probe.Observe(
          inferred_cap != 0, refresh_cap_confirmed, refresh, native_period_us,
          native_slots, recent_cadence.Period(), recent_cadence.Ready(),
          wait_bound || render_recovery.Active());
      const bool want_clamp = decision != DfgClampProbeTracker::Decision::probing;
      const uint32_t logged_cap =
          decision == DfgClampProbeTracker::Decision::confirmed_vrr ? inferred_cap :
          (decision == DfgClampProbeTracker::Decision::confirmed_refresh ?
               static_cast<uint32_t>(std::lround(refresh)) : 0u);
      SetDfgClampState(want_clamp, decision, logged_cap, dfg_probe.ProbeFrames());
    }
  } else {
    dfg_probe.Reset();
    SetDfgClampState(false, DfgClampProbeTracker::Decision::probing, 0, 0);
  }
  const bool non_vrr_active = dfg_clamp_engaged && refresh_cap_confirmed && (inferred_cap == 0);
  non_vrr_clamp_active.store(non_vrr_active, std::memory_order_relaxed);
  if (!non_vrr_active && (queue_pacer.Active() || queue_pacer_limit.load(std::memory_order_relaxed))) {
    ResetQueuePacerLocked();
  }

  // Observe the actual cadence of real frames. This includes game-side
  // pacing, which the driver's estimation interval need not include.
  const bool paired = cadence.Ready() && std::abs(target*cadence.Period()/1000.-2.)<.005;
  const bool stable = steady || paired;
  const bool sub2_ready = sub2::Available() && sub2_activation.Ready();
  double sub2_demand = sub2_ready ? sub2_activation.Desired(target, stats.reflex_driven) : 0;
  if (std::abs(sub2_demand-2.)<.005) sub2_demand=2.;
  const bool retained = sub2_ready && sub2_activation.Update(sub2_demand,target);
  const double transition_ms = (dfg_clamp_engaged && recent_cadence.Ready()) ? recent_cadence.Period() : smooth_ms;
  const double effective_period_ms = stable ? cadence.Period() : transition_ms;
  double desired = retained ? std::clamp(sub2_demand,1.,2.) :
                              target * effective_period_ms / 1000.;
  if (non_vrr_active && last_work_period_ms > 0.0 && refresh >= 20.0) {
    const double engage_ms = std::max(10.0, 2000.0 / refresh);
    desired = UnblockedWorkDesired(desired, effective_period_ms, target, last_work_period_ms,
                                   smooth_reflex_sleep_ms,
                                   last_present_queue_ms > 0.0 ? last_present_queue_ms : 0.0,
                                   engage_ms, queue_pacer.Draining());
    if (retained) desired = std::clamp(desired, 1.0, 2.0);
  }
  if (stable && std::abs(desired-2.)<.005) desired=2.;
  const auto mode = static_cast<sl::DLSSGMode>(native_mode.load());
  const bool explicit_dynamic = mode == sl::DLSSGMode::eDynamic;
  const bool driver_dynamic = mode == sl::DLSSGMode::eOn;
  const bool vrr_follower_enabled = ReadVrrFollowerToggle(now);
  const bool eligible_vrr_follower = vrr_follower_enabled;
  const bool can_probe = !eligible_vrr_follower && (explicit_dynamic || driver_dynamic) && sub2::Available() && stats.reflex_driven && dfg_clamp_engaged;
  const bool metered_2x = matching_group && native_slots == 2 && (explicit_dynamic || confirmed_driver_cap.Value());
  if (retained || eligible_vrr_follower) sub2_probe.Reset();
  else sub2_probe.Select(target, ratio, desired, can_probe &&
                       (sub2_probe.Active() || (metered_2x && paced_group)), now);
  last_desired_diag = desired;
  last_sub2_latched_diag = retained;
  last_sub2_probe_diag = sub2_probe.Active();
  const double whole = std::round(desired);
  if (!eligible_vrr_follower &&
      sub2::Available() && !stable && !retained && desired>1.0 && desired<2.0) {
    ratio = 0.0;
    stats.requested_ratio = 1.0f;
    delivered_ratio_this_present = ActivePacerRatio(false, 0.0, output[0] + 1u);
    sub2::EndMeasurement();
    return;
  }
  const uint32_t cur_snap = snapped_integer_mult.load(std::memory_order_relaxed);
  const double vrr_target_out = (stats.refresh >= 48.0)
      ? std::min(static_cast<double>(target), stats.refresh - (stats.refresh * stats.refresh) / 3600.0)
      : static_cast<double>(target);
  const double uncapped_ratio_snap = (cur_snap >= 2u && last_work_period_ms > 0.5 && smooth_reflex_sleep_ms > 0.5 && vrr_target_out > 1.0)
      ? (vrr_target_out * last_work_period_ms / 1000.0) : 0.0;
  const bool snap_release_sub2 = (cur_snap == 2u && sub2::Available() && uncapped_ratio_snap > 0.05 && uncapped_ratio_snap < 1.70);
  const bool allow_sub2=retained || snap_release_sub2 || (sub2::Available() && stable && sub2_probe.Active());
  if (!allow_sub2 && steady && std::abs(whole - desired) <= .035) desired=whole;
  const bool stock_skipped = output[0] == 0;
  if (stock_skipped) {
    ++stats.native_skips;
    // Reflex can choose 1x on isolated frames of a steady, externally
    // locked game, and DfgClamp forces maxMultiplier=1 which reports 1x.
    // Keep the <1.92 guard while warming up Sub-2x, without dropping >=1.92x on !stable.
    if (!eligible_vrr_follower &&
        ((!clamp_was_active && !stable && !retained) || (desired < 1.92 && !allow_sub2))) {
      ratio = 0.0;
      stats.requested_ratio = 1.0f;
      delivered_ratio_this_present = ActivePacerRatio(false, 0.0, output[0] + 1u);
      sub2::EndMeasurement();
      return;
    }
  }
  if ((selector_owner && selector_owner != context) || queued == pending.size()) {
    Reject();
    return;
  }
  selector_owner = context;
  const double minimum=allow_sub2 ? 1.0 : 2.0;
  const double controller_desired =
      (queue_pacer.Draining() && queue_pacer.HeldRatio() > 0.0)
          ? std::min(desired, queue_pacer.HeldRatio())
          : desired;
  const double budgeted = budget.Limit(controller_desired);
  const double normal_goal = DfgClampHonored(dfg_clamp_engaged, stats.stock_count)
      ? budgeted
      : proven_pacing.Limit(render_recovery.Limit(budgeted, target), target);
  double goal=startup_pair.Limit(normal_goal,target,now,stats.reflex_driven,
      last_throughput.real_fps,last_throughput.work_ms,last_throughput.wait_ms);
  goal = sub2_probe.Limit(goal);
  const double ceiling = retained ? 2. : static_cast<double>(maximum + 1);
  double raw_bounded = std::clamp(goal, 1.0, ceiling);
  if (cur_snap >= 2u && uncapped_ratio_snap > 0.05 && uncapped_ratio_snap < static_cast<double>(cur_snap) - 0.05) {
    raw_bounded = std::min(raw_bounded, std::clamp(uncapped_ratio_snap, 1.0, ceiling));
  }
  const double previous_ratio=ratio;
  double bounded = sub2_probe.Active() ? raw_bounded : SnapIntegerBoundary(raw_bounded, previous_ratio, minimum, ceiling);
  bool vrr_follower_snapped = false;
  if (eligible_vrr_follower) {
    double vrr_input_ratio = raw_bounded;
    if (!monitor_indirect && target > 1.0 && vrr_target_out > 1.0 && !(cur_snap >= 2u && uncapped_ratio_snap > 0.05 && raw_bounded <= uncapped_ratio_snap + 1e-4)) {
      vrr_input_ratio = raw_bounded * (vrr_target_out / static_cast<double>(target));
    }
    const double vrr_ratio = vrr_follower.Select(true, vrr_input_ratio, 1.0, ceiling, now);
    if (std::abs(vrr_ratio - 1.0) < 1e-6) {
      ratio = 0.0;
      stats.requested_ratio = 1.0f;
      snapped_integer_mult.store(0u, std::memory_order_relaxed);
      vrr_follower_active.store(true, std::memory_order_relaxed);
      output[0] = 0;
      output[1] = 0;
      output[2] = (static_cast<uint8_t>(output[7]) == 0 ? 1u : 0u);
      delivered_ratio_this_present = ActivePacerRatio(false, 0.0, 1u);
      sub2::EndMeasurement();
      return;
    }
    if (vrr_ratio >= 2.0 && std::abs(vrr_ratio - std::round(vrr_ratio)) < 1e-6) {
      bounded = vrr_ratio;
      vrr_follower_snapped = true;
    }
  } else {
    vrr_follower.Reset();
  }
  stats.requested_ratio = static_cast<float>(bounded);
  double pace_period_ms = recent_cadence.Period();
  if (non_vrr_active && last_work_period_ms > 0.0 && last_work_period_ms * 1.04 < pace_period_ms) {
    pace_period_ms = last_work_period_ms * 1.04;
  }
  vrr_follower_active.store(vrr_follower_snapped, std::memory_order_relaxed);
  if (vrr_follower_snapped) {
    ratio = bounded;
  } else {
    ratio = StepClampedRatio(ratio, bounded, minimum, ceiling, retained,
                             dfg_clamp_engaged && recent_cadence.Ready(),
                             steady, target, pace_period_ms);
    if (std::abs(bounded - std::round(bounded)) < 1e-6 && std::abs(ratio - bounded) <= 0.03) ratio = bounded;
  }
  {
    const double rn = std::round(ratio);
    const bool active_snap = (rn >= 2.0 && std::abs(ratio - rn) < 1e-6 && std::abs(bounded - rn) < 1e-6);
    snapped_integer_mult.store(active_snap ? static_cast<uint32_t>(rn) : 0u, std::memory_order_relaxed);
  }
  const double snapped_n = std::round(ratio);
  if (snapped_n >= 2.0 && std::abs(ratio - snapped_n) < 1e-6 && std::abs(previous_ratio - snapped_n) < 1e-6) slot_error = 0.0;
  const double end = slot_error + ratio;
  const auto slots = static_cast<uint32_t>(std::floor(end + 0.5));
  const double flip_real_ms = recent_cadence.Ready() ? recent_cadence.Period() : smooth_ms;
  const double flip_min_ms = stats.refresh > 1.0 ? (1000.0 / stats.refresh) : 0.0;
  auto aligned_phase = [&](uint32_t idx_zero, uint32_t total_slots) -> float {
    const double uniform = static_cast<double>(idx_zero + 1) / static_cast<double>(total_slots);
    if (flip_real_ms > 0.0 && flip_min_ms > 0.0 && (flip_real_ms / static_cast<double>(total_slots)) < flip_min_ms) {
      const double hw_pos = (static_cast<double>(idx_zero + 1) * flip_min_ms) / flip_real_ms;
      const double max_pos = 1.0 - 0.001 * static_cast<double>(total_slots - 1 - idx_zero);
      return static_cast<float>(std::clamp(hw_pos, 0.001, std::max(0.001, max_pos)));
    }
    return static_cast<float>(uniform);
  };
  if (!vrr_follower_snapped && (ratio<2.0 || (retained && ratio==2.0))) {
    const bool real_only=slots==1;
    const float phase=real_only ? .5f : aligned_phase(0, 2);
    bool repeated=false;
    if (!sub2::Schedule(context,real_only,phase,repeated)) {
      ratio=previous_ratio;
      return;
    }
    if (repeated) ratio=previous_ratio;
    else slot_error=end-slots;
    resume_sub2_target = stats.target;
    if (stock_skipped) ++stats.recovered_skips;
    output[0]=output[1]=1;
    output[2]=1+(static_cast<uint8_t>(output[7])==0 ? 1u : 0u);
    delivered_ratio_this_present = ActivePacerRatio(true, ratio, slots);
    return;
  }
  resume_sub2_target = 0;
  sub2::EndMeasurement();
  Pair pair;
  pair.count = slots - 1;
  pair.changed_phase = true;
  for (uint32_t i = 0; i < pair.count; ++i)
    pair.phases[i] = aligned_phase(i, slots);
  slot_error = end - slots;
  if (sub2::Available()) {
    const auto id=sub2::FrameId(context);
    keyed_phases[id%keyed_phases.size()]={context,id,pair,1};
  } else {
    pending[(head + queued++) % pending.size()] = pair;
  }
  if (stock_skipped) ++stats.recovered_skips;
  output[0] = pair.count;
  output[1] = pair.count;
  output[2] = pair.count + (static_cast<uint8_t>(output[7]) == 0 ? 1u : 0u);
  delivered_ratio_this_present = ActivePacerRatio(true, ratio, slots);
}

template<size_t provider>
uint32_t OnCompute(void* data, uint8_t multiple) {
  const auto result = compute_original[provider](data, multiple);
#ifdef NATIVE_PROVIDER_PROBE
  ++probe_calls[provider];
#endif
  if (result != 1 || !data) return result;
  auto* input = static_cast<uint8_t*>(data);
  uint32_t index, count;
  float stock;
  std::memcpy(&index, input + 0x52c, sizeof(index));
  std::memcpy(&count, input + 0x530, sizeof(count));
  std::memcpy(&stock, input + 0x534, sizeof(stock));
  if (count < 1 || count > 5 || index < 1 || index > count) return result;
#ifdef NATIVE_PROVIDER_PROBE
  if (std::isfinite(stock) && stock > 0 && stock < 1) {
    ++probe_counts[provider][count];
    if (!probe_stack_recorded[provider].exchange(true)) LogProviderStack(provider);
  }
  return result;
#endif
  saw_supported_compute = true;
  const bool explicit_dynamic = native_mode.load() == static_cast<uint32_t>(sl::DLSSGMode::eDynamic);
  if (explicit_dynamic) ++native_evaluations;
  float sub2_phase=stock;
  if (sub2::ConsumePhase(index,count,stock,sub2_phase)) {
    if (!explicit_dynamic) ++native_evaluations;
    std::memcpy(input+0x534,&sub2_phase,sizeof(sub2_phase));
    return result;
  }
  std::lock_guard guard(lock);
  if (!armed || fixed_integer.load()) return result;
  FramePhases* keyed=nullptr;
  if (sub2::Available()) {
    void* owner=nullptr;
    uint64_t id=0;
    if (!sub2::WorkerIdentity(owner,id)) return result;
    auto& frame=keyed_phases[id%keyed_phases.size()];
    if (frame.owner!=owner || frame.id!=id) return result;
    keyed=&frame;
  } else if (!queued) return result;
  auto& next=keyed ? keyed->next : next_index;
  if (next == 1 && index != 1) return result;
  Pair& pair = keyed ? keyed->pair : pending[head];
  if (count != pair.count || index != next ||
      !std::isfinite(stock) || std::abs(stock - static_cast<float>(index) / static_cast<float>(count + 1)) > 0.00001f) {
    stats.expected_count = pair.count;
    stats.expected_index = next;
    stats.seen_count = count;
    stats.seen_index = index;
    Reject();
    return result;
  }
  const float phase = pair.phases[index - 1];
  std::memcpy(input + 0x534, &phase, sizeof(float));
  if (std::abs(phase - stock) > 0.00001f) pair.changed_phase = true;
  if (index == count) {
    ++completed_counts[count + 1];
    if (pair.changed_phase) ++changed_groups;
    if (keyed) keyed->owner=nullptr;
    else {
      head = (head + 1) % pending.size();
      --queued;
      next_index = 1;
    }
  } else {
    ++next;
  }
  ++stats.phases;
  last_phase = now;
  return result;
}

double NativeNow() {
  static const double scale = [] {
    LARGE_INTEGER frequency;
    QueryPerformanceFrequency(&frequency);
    return 1000.0 / frequency.QuadPart;
  }();
  LARGE_INTEGER clock;
  QueryPerformanceCounter(&clock);
  return clock.QuadPart * scale;
}

struct MonitorDisplayInfo {
  bool indirect = false;
  double refresh_hz = 0.0;
};

MonitorDisplayInfo QueryMonitorDisplayInfo(HMONITOR monitor) {
  MonitorDisplayInfo info{};
  if (!monitor) return info;
  MONITORINFOEXW mi{};
  mi.cbSize = sizeof(mi);
  if (!GetMonitorInfoW(monitor, &mi)) return info;

  UINT32 path_count = 0, mode_count = 0;
  if (GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &path_count, &mode_count) == ERROR_SUCCESS &&
      path_count > 0 && mode_count > 0) {
    std::vector<DISPLAYCONFIG_PATH_INFO> paths(path_count);
    std::vector<DISPLAYCONFIG_MODE_INFO> modes(mode_count);
    if (QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &path_count, paths.data(),
                           &mode_count, modes.data(), nullptr) == ERROR_SUCCESS) {
      paths.resize(path_count);
      for (const auto& path : paths) {
        DISPLAYCONFIG_SOURCE_DEVICE_NAME source_name{};
        source_name.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME;
        source_name.header.size = sizeof(source_name);
        source_name.header.adapterId = path.sourceInfo.adapterId;
        source_name.header.id = path.sourceInfo.id;
        if (DisplayConfigGetDeviceInfo(&source_name.header) != ERROR_SUCCESS) continue;
        if (_wcsicmp(source_name.viewGdiDeviceName, mi.szDevice) != 0) continue;

        const uint32_t tech = static_cast<uint32_t>(path.targetInfo.outputTechnology);
        bool indirect = (tech == 16u || tech == 17u);
        if (!indirect) {
          DISPLAYCONFIG_ADAPTER_NAME adapter{};
          adapter.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_ADAPTER_NAME;
          adapter.header.size = sizeof(adapter);
          adapter.header.adapterId = path.targetInfo.adapterId;
          if (DisplayConfigGetDeviceInfo(&adapter.header) == ERROR_SUCCESS) {
            indirect = (_wcsnicmp(adapter.adapterDevicePath, L"\\\\?\\ROOT#", 9) == 0 ||
                        _wcsnicmp(adapter.adapterDevicePath, L"\\\\?\\SWD#", 8) == 0);
          }
        }
        info.indirect = indirect;
        if (path.targetInfo.refreshRate.Denominator > 0) {
          info.refresh_hz = static_cast<double>(path.targetInfo.refreshRate.Numerator) /
                            static_cast<double>(path.targetInfo.refreshRate.Denominator);
        }
        break;
      }
    }
  }
  if (info.refresh_hz < 20.0 || info.refresh_hz > 1000.0) {
    DEVMODEW dm{};
    dm.dmSize = sizeof(dm);
    if (EnumDisplaySettingsW(mi.szDevice, ENUM_CURRENT_SETTINGS, &dm) && dm.dmDisplayFrequency >= 20) {
      info.refresh_hz = static_cast<double>(dm.dmDisplayFrequency);
    }
  }
  return info;
}

// Time only the game's existing sleep call, on the calling thread. Sleep
// inside Present is already measured by the Present duration.
sl::Result OnNativeReflexSleep(const sl::FrameToken& frame) {
  const double start = NativeNow();
  const auto result = reflex_sleep_original(frame);
  if (result == sl::Result::eOk) {
    reflex_sleep_observed = true;
    if (!inside_native_present) {
      reflex_frame_id=static_cast<uint32_t>(frame);
      have_native_sleep=true;
      last_native_sleep_tick_ms.store(GetTickCount64(), std::memory_order_relaxed);
      const double elapsed_ms = std::max(0.0, NativeNow() - start);
      native_reflex_wait_ms += elapsed_ms;
      reflex_sleep_accum_us.fetch_add(static_cast<uint64_t>(std::llround(elapsed_ms * 1000.0)),
                                      std::memory_order_relaxed);
    }
  }
  return result;
}

sl::Result OnNativePCLSetMarker(sl::PCLMarker marker, const sl::FrameToken& frame) {
  thread_local bool inside_indirect_sleep = false;
  if (!inside_indirect_sleep &&
      marker == sl::PCLMarker::eSimulationStart &&
      reflex_sleep_original != nullptr &&
      ShouldRunIndirectFallbackSleep(
          current_monitor_indirect.load(std::memory_order_relaxed),
          current_foreground.load(std::memory_order_relaxed),
          indirect_reflex_active.load(std::memory_order_relaxed),
          game_reflex_mode_atomic.load(std::memory_order_relaxed),
          GetTickCount64(),
          last_native_sleep_tick_ms.load(std::memory_order_relaxed))) {
    inside_indirect_sleep = true;
    const auto sleep_res = reflex_sleep_original(frame);
    inside_indirect_sleep = false;
    if (sleep_res == sl::Result::eOk) {
      indirect_fallback_frame_id.store(static_cast<uint32_t>(frame), std::memory_order_relaxed);
      if (indirect_fallback_sleeps.fetch_add(1, std::memory_order_relaxed) == 0 && native_log) {
        native_log("Indirect display: FG-OFF Reflex sleep active before eSimulationStart.");
      }
    }
  }
  return pcl_set_marker_original(marker, frame);
}

ResolvedReflexOptions ComputeResolvedReflex(const sl::ReflexOptions& options, uint32_t cap) {
  const bool indirect = current_monitor_indirect.load(std::memory_order_relaxed);
  bool non_vrr = non_vrr_clamp_active.load(std::memory_order_relaxed);
  const double refresh_hz =
      static_cast<double>(current_monitor_refresh_mhz.load(std::memory_order_relaxed)) / 1000.0;
  uint32_t pacer_us = queue_pacer_limit.load(std::memory_order_relaxed);
  const uint32_t snap_n = snapped_integer_mult.load(std::memory_order_relaxed);
  const bool vrr_follow = vrr_follower_active.load(std::memory_order_relaxed);
  if (vrr_follow) {
    non_vrr = false;
    pacer_us = 0u;
  }
  if (snap_n >= 2u && refresh_hz >= 48.0) {
    const double base_vrr_ceiling = refresh_hz - (refresh_hz * refresh_hz) / 3600.0;
    const double safe_ceiling = (!vrr_follow && (non_vrr || indirect))
        ? refresh_hz
        : base_vrr_ceiling;
    const double target_out = std::min(
        safe_ceiling,
        cap ? static_cast<double>(cap) : refresh_hz);
    if (target_out > 1.0) {
      const uint32_t snap_us = static_cast<uint32_t>(
          std::ceil(1000000.0 * static_cast<double>(snap_n) / target_out));
      pacer_us = std::max(pacer_us, snap_us);
    }
  }
  return ResolveReflexOptions(
      indirect, refresh_hz, static_cast<uint32_t>(options.mode), options.frameLimitUs, cap,
      real_cadence_limit.load(std::memory_order_relaxed),
      pacer_us,
      non_vrr);
}

float LimitDynamic(float requested, uint32_t cap) {
  const auto paired = paired_native_target.load();
  if (requested>paired*.5f && requested<paired && cap>=requested)
    return static_cast<float>(paired);
  if (!cap) return requested;
  if (requested == 0 && inferred_native_target.load()) return static_cast<float>(cap);
  return std::min(requested, static_cast<float>(cap));
}

void ApplyNativeCaps(uint32_t cap) {
  const std::lock_guard guard(options_lock);
  const bool indirect = current_monitor_indirect.load(std::memory_order_relaxed);
  if (have_reflex_options) {
    const auto resolved = ComputeResolvedReflex(game_reflex_options, cap);
    if (resolved.mode != static_cast<uint32_t>(applied_reflex_mode) ||
        resolved.frame_limit_us != applied_reflex_limit) {
      auto options = game_reflex_options;
      options.mode = static_cast<sl::ReflexMode>(resolved.mode);
      options.frameLimitUs = resolved.frame_limit_us;
      if (reflex_options_original(options) == sl::Result::eOk) {
        applied_reflex_mode = options.mode;
        applied_reflex_limit = options.frameLimitUs;
        indirect_reflex_active.store(indirect && resolved.mode != 0u, std::memory_order_relaxed);
        if (!queue_pacer_limit.load(std::memory_order_relaxed) && native_log) {
          char line[192];
          std::snprintf(line, sizeof(line),
                        "Native Reflex options: mode %u (applied %u), frameLimitUs %u (applied %u us)",
                        static_cast<uint32_t>(game_reflex_options.mode), resolved.mode,
                        game_reflex_options.frameLimitUs, resolved.frame_limit_us);
          native_log(line);
        }
      }
    } else {
      indirect_reflex_active.store(indirect && resolved.mode != 0u, std::memory_order_relaxed);
    }
    inferred_reflex_cap_applied.store(
        InferredReflexCapApplied(game_reflex_options.frameLimitUs, applied_reflex_limit, cap,
                                 inferred_native_target.load()),
        std::memory_order_relaxed);
  }
  if (have_fg_options) {
    const auto target = LimitDynamic(game_fg_options.dynamicTargetFrameRate, cap);
    if (target != applied_fg_target) {
      auto options = game_fg_options;
      options.dynamicTargetFrameRate = target;
      if (options_original(sl::ViewportHandle(game_viewport), options) == sl::Result::eOk) {
        applied_fg_target = target;
        char line[160];
        std::snprintf(line, sizeof(line), "Native Dynamic output target %.2f FPS (game requested %.2f)",
                      target, game_fg_options.dynamicTargetFrameRate);
        native_log(line);
      }
    }
  }
}

sl::Result OnNativeReflexOptions(const sl::ReflexOptions& options) {
  const std::lock_guard guard(options_lock);
  const bool indirect = current_monitor_indirect.load(std::memory_order_relaxed);
  if (options.structVersion != sl::kStructVersion1 || options.next) {
    if (have_reflex_options) {
      game_reflex_known_atomic.store(false, std::memory_order_relaxed);
      reflex_config_epoch.fetch_add(1, std::memory_order_release);
    }
    have_reflex_options = false;
    indirect_reflex_active.store(false, std::memory_order_relaxed);
    inferred_reflex_cap_applied.store(false, std::memory_order_relaxed);
    return reflex_options_original(options);
  }
  auto applied = options;
  const auto cap = effective_native_target.load();
  const auto resolved = ComputeResolvedReflex(options, cap);
  applied.mode = static_cast<sl::ReflexMode>(resolved.mode);
  applied.frameLimitUs = resolved.frame_limit_us;
  const auto result = reflex_options_original(applied);
  if (result == sl::Result::eOk) {
    const bool reflex_changed = !have_reflex_options ||
        game_reflex_options.mode != options.mode ||
        game_reflex_options.frameLimitUs != options.frameLimitUs ||
        applied_reflex_mode != applied.mode ||
        applied_reflex_limit != applied.frameLimitUs;
    game_reflex_options = options;
    applied_reflex_mode = applied.mode;
    applied_reflex_limit = applied.frameLimitUs;
    have_reflex_options = true;
    indirect_reflex_active.store(indirect && applied.mode != sl::ReflexMode::eOff, std::memory_order_relaxed);
    game_reflex_mode_atomic.store(static_cast<uint32_t>(options.mode), std::memory_order_relaxed);
    game_reflex_limit_atomic.store(options.frameLimitUs, std::memory_order_relaxed);
    game_reflex_known_atomic.store(true, std::memory_order_relaxed);
    if (reflex_changed) {
      reflex_config_epoch.fetch_add(1, std::memory_order_release);
      if (native_log) {
        char line[192];
        std::snprintf(line, sizeof(line),
                      "Native Reflex options: mode %u (applied %u), frameLimitUs %u (applied %u us)",
                      static_cast<uint32_t>(options.mode), static_cast<uint32_t>(applied.mode),
                      options.frameLimitUs, applied.frameLimitUs);
        native_log(line);
      }
    }
    inferred_reflex_cap_applied.store(
        InferredReflexCapApplied(options.frameLimitUs, applied_reflex_limit, cap,
                                 inferred_native_target.load()),
        std::memory_order_relaxed);
  }
  return result;
}

sl::Result OnNativeOptions(const sl::ViewportHandle& viewport, const sl::DLSSGOptions& options) {
  const auto result = [&] {
    const std::lock_guard guard(options_lock);
    const bool supported = options.mode == sl::DLSSGMode::eDynamic &&
                           options.structVersion == sl::kStructVersion5 && !options.next &&
                           std::isfinite(options.dynamicTargetFrameRate);
    if (!supported) {
      const auto status = options_original(viewport, options);
      if (status == sl::Result::eOk) {
        have_fg_options = false;
        game_dynamic_target = 0;
      }
      return status;
    }
    auto applied = options;
    applied.dynamicTargetFrameRate = LimitDynamic(options.dynamicTargetFrameRate, effective_native_target.load());
    const auto status = options_original(viewport, applied);
    if (status == sl::Result::eOk) {
      game_fg_options = options;
      game_viewport = static_cast<uint32_t>(viewport);
      game_dynamic_target = options.dynamicTargetFrameRate;
      applied_fg_target = applied.dynamicTargetFrameRate;
      have_fg_options = true;
    }
    return status;
  }();
  const auto mode = static_cast<uint32_t>(options.mode);
  if (result != sl::Result::eOk) return result;
  // eOn on a Dynamic-capable options structure is an explicit fixed mode.
  // Legacy one-frame eOn has no Dynamic control in the game itself.
  const bool fixed = options.mode == sl::DLSSGMode::eOn &&
                     (options.structVersion >= sl::kStructVersion5 || options.numFramesToGenerate > 1);
  const bool mode_changed = mode != native_mode.exchange(mode);
  const bool fixed_changed = fixed != fixed_integer.exchange(fixed);
  if (mode_changed || fixed_changed) {
    {
      const std::lock_guard guard(lock);
      if (fixed) refocus_recovery.Clear();
      else if (options.mode==sl::DLSSGMode::eOff) refocus_recovery.Interrupt();
    }
    char line[160];
    std::snprintf(line, sizeof(line), "Game DLSS-G mode %u, option version %zu, integer generated frames %u",
                  mode, options.structVersion, options.numFramesToGenerate);
    native_log(line);
    if (options.mode != sl::DLSSGMode::eDynamic) {
      Configure(0, false, true);
      paired_native_target=0;
      real_cadence_limit=0;
      sub2::SelectAsyncPresentation(false);
      ApplyNativeCaps(0);
    }
  }
  return result;
}

sl::Result OnNativeState(const sl::ViewportHandle& viewport, sl::DLSSGState& state, const sl::DLSSGOptions* options) {
  const auto result = state_original(viewport, state, options);
  if (result == sl::Result::eOk && state.status == sl::DLSSGStatus::eOk && state.numFramesActuallyPresented) {
    ++native_state_samples;
    native_presented += state.numFramesActuallyPresented;
  }
  return result;
}

// Native games keep ownership of FG options, the Reflex token, and the state read.
struct NativeDelivery {
  struct FocusReference {
    HWND window=nullptr;
    HMONITOR monitor=nullptr;
    void* owner=nullptr;
    uint32_t density=0, period=0, game_limit=0;
    float target=0, base=0;
    int32_t baseline=0;
    sl::ReflexMode mode=sl::ReflexMode::eOff;
    double time=0;
    bool suspended=false;
  } focus;
  sub2::SubmissionCounts previous;
  double start=0;
  void* async_owner=nullptr;
  double focus_route_deadline=0;
  unsigned shortfall=0, async_windows=0, paired_windows=0, slow_windows=0;
  OverlayIntegerMeter overlay_integer;
  bool failed=false;
  float delivery_before=0, paired_base=0;
  uint64_t last_reflex_frame=0;
  ReflexCadenceTrial reflex;
  void Stop(bool preserve_focus=false) {
    const auto saved=focus;
    if (async_owner) sub2::SelectAsyncPresentation(false);
    paired_native_target=0;
    real_cadence_limit=0;
    sync_integer_tick.store(0, std::memory_order_relaxed);
    integer_meter.Publish(kOverlayIntegerMapping,0);
    *this={};
    if (preserve_focus && saved.owner) {
      focus=saved;
      focus.suspended=true;
    }
  }

  bool integer_lock_reported=false;

  void Observe(const Stats& s,double now_ms,HWND window) {
    const auto counts=sub2::ReadSubmissions();
    const auto monitor=MonitorFromWindow(window,MONITOR_DEFAULTTONULL);
    if (async_owner && async_owner!=counts.owner) Stop();
    if (focus.owner && (focus.owner!=counts.owner || focus.window!=window || focus.monitor!=monitor ||
                        focus.density!=s.target || now_ms-focus.time>300000.)) focus={};
    if (focus.suspended && !async_owner && !failed && s.reflex_driven && s.pacing_target>0 &&
        std::abs(s.pacing_target-focus.target)<=.5f && sub2::SelectAsyncPresentation(true)) {
      async_owner=counts.owner;
      delivery_before=1.f;
      focus_route_deadline=now_ms+5000.;
      const std::lock_guard guard(lock);
      startup_pair.Begin(s.pacing_target,focus.base,now_ms);
      native_log("Native Dynamic focus resume: revalidating measured paired presentation.");
    }
    // Independent display-only window: never change the pacing observation cadence.
    const auto meter=overlay_integer.Observe(counts.owner,counts.real,counts.generated,
        now_ms,s.requested_ratio,s.vendor_dynamic && s.target!=0);
    const uint64_t sync_tick = sync_integer_tick.load(std::memory_order_relaxed);
    const bool sync_fresh = sync_tick != 0 && (GetTickCount64() - sync_tick) < 1500;
    if (meter.publish && (meter.payload || !sync_fresh)) {
      integer_meter.Publish(kOverlayIntegerMapping,
          meter.payload ? (GetTickCount64()<<32)|meter.payload : 0);
    }
    if (!start || counts.owner!=previous.owner || counts.real<previous.real || counts.generated<previous.generated) {
      integer_lock_reported=false;
      previous=counts;
      start=now_ms;
      return;
    }
    const double elapsed=now_ms-start;
    if (elapsed<2000.) return;
    const auto real_count=counts.real-previous.real;
    const auto generated_count=counts.generated-previous.generated;
    const float base=static_cast<float>(1000.*real_count/elapsed);
    const float output=static_cast<float>(1000.*(real_count+generated_count)/elapsed);
    previous=counts;
    start=now_ms;

    if (counts.owner && window && monitor && s.vendor_dynamic && s.reflex_driven &&
        s.pacing_target>0 && real_count>=12 && generated_count && output/base<=6.05f) {
      const std::lock_guard guard(lock);
      const bool locked=NativeIntegerLock(s.pacing_target,base,output,s.native_period_ms,elapsed,
                                          s.stock_count+1,refocus_recovery.FreshReference(s.target,now_ms));
      refocus_recovery.Observe(s.pacing_target,s.target,base,output,s.requested_ratio,now_ms,locked);
      if (locked && !integer_lock_reported) {
        char message[200];
        std::snprintf(message,sizeof(message),
                      "Native integer pacing lock: %ux, base %.1f FPS, prior base %.1f FPS, native period %.3f ms.",
                      s.stock_count+1,base,refocus_recovery.Reference(),s.native_period_ms);
        native_log(message);
      }
      integer_lock_reported=locked;
    }
    if (!counts.owner || !s.measured || !s.reflex_driven || !s.pacing_target || base<=0 ||
        s.real_fps<=0 || std::abs(base/s.real_fps-1.f)>.12f) {
      shortfall=0;
      return;
    }
    {
      const std::lock_guard guard(lock);
      driver_pacing.NoteVerifiedFullPair(s.pacing_target,base,output);
    }
    if (paired_native_target && base<.95f*paired_base) {
      if (++slow_windows>=8) {paired_native_target=0; paired_base=0; slow_windows=0;}
    } else slow_windows=0;
    const bool paired_now=std::abs(s.requested_ratio-2.f)<.01f &&
        std::abs(output/s.pacing_target-1.f)<.02f && std::abs(output/base-2.f)<.035f;
    if (!paired_native_target && paired_now) {
      if (++paired_windows>=2) {
        paired_native_target=static_cast<uint32_t>(std::lround(s.pacing_target));
        paired_base=base;
      }
    } else paired_windows=0;
    constexpr float native_async_ceiling=2.12f;
    if (s.requested_ratio<=1.f || s.requested_ratio>native_async_ceiling) {
      if (async_owner && (!focus.suspended || now_ms>=focus_route_deadline)) Stop();
      return;
    }
    const float expected=base*s.requested_ratio;
    if (!async_owner && !failed) {
      if (output<.94f*expected || (paired_base>0 && base<.98f*paired_base)) {
        if (++shortfall>=2 && sub2::SelectAsyncPresentation(true)) {
          async_owner=counts.owner;
          delivery_before=output/expected;
          native_log("Native asynchronous presentation selected after sustained submission shortfall.");
        }
      } else shortfall=0;
      return;
    }
    if (!async_owner) return;
    if (++async_windows==2 && output/expected<.97f && output/expected<delivery_before+.04f) {
      Stop();
      failed=true;
      native_log("Native asynchronous presentation restored vendor selection.");
      return;
    }

    const auto query=reflex_state.load();
    const auto frame_id=reflex_frame_id.load();
    if (!query || !frame_id || !have_native_sleep.load()) return;
    sl::ReflexOptions native_options{};
    {
      const std::lock_guard guard(options_lock);
      if (!have_reflex_options) return;
      native_options=game_reflex_options;
    }
    sl::ReflexState state{};
    if (query(state)!=sl::Result::eOk) return;
    const auto latency=reflex_report::Summarize(state,last_reflex_frame,frame_id);
    if (latency.frames<6) return;
    bool resumed=false;
    if (focus.suspended && paired_now && std::abs(base/focus.base-1.f)<.015f) {
      if (focus.period && focus.game_limit==native_options.frameLimitUs && focus.mode==native_options.mode)
        resumed=reflex.Resume(s.pacing_target,focus.base,focus.period,focus.baseline);
      focus.suspended=false;
    }
    if (s.requested_ratio<=2.f && (resumed || async_windows>=2)) {
      const auto event=resumed ? ReflexCadenceTrial::Event::started :
          reflex.Observe(s.pacing_target,base,output,latency.total_us,latency.game_us);
      real_cadence_limit=reflex.PeriodUs();
      if (event==ReflexCadenceTrial::Event::started)
        native_log(resumed ? "Native Reflex measured cadence revalidated after focus return." :
                            "Native Reflex measured-cadence sleep started.");
      if (event==ReflexCadenceTrial::Event::retained)
        native_log("Native Reflex measured-cadence sleep retained.");
      if (event==ReflexCadenceTrial::Event::restored)
        native_log("Native Reflex measured-cadence sleep restored original limit.");
    }
    if (!focus.suspended && paired_now && monitor && paired_native_target &&
        std::abs(output/s.pacing_target-1.f)<.005f) {
      const auto period=reflex.RetainedPeriodUs();
      focus={window,monitor,counts.owner,s.target,period,native_options.frameLimitUs,s.pacing_target,
             base,reflex.BaselineUs(),native_options.mode,now_ms,false};
    }
  }
};

uint8_t OnNativePresent(void* context, uint32_t a, uint32_t b, uint32_t c) {
  if (inside_native_present) return present_original(context, a, b, c);
  DWORD foreground_process = 0;
  const HWND foreground=GetForegroundWindow();
  GetWindowThreadProcessId(foreground, &foreground_process);
  const double sleep_ms = native_reflex_wait_ms;
  native_reflex_wait_ms = 0;
  const double game_sleep_ms =
      static_cast<double>(reflex_sleep_accum_us.exchange(0, std::memory_order_relaxed)) / 1000.0;
  const double observed_sleep_ms = std::max(sleep_ms, game_sleep_ms);
  static const bool identified=(native_log("DfgClamp v11r2-TabletPCL-r4-BundledSub2-r1 test build (bundled/cached verified provider sub-2x & DfgClamp hooks)."),true);
  (void)identified;
  const double begin = NativeNow();
  const bool foreground_usable=foreground_process==GetCurrentProcessId();
  current_foreground.store(foreground_usable, std::memory_order_relaxed);
  bool display_context_changed = false;
  uintptr_t fg_monitor = 0;
  if (foreground_usable) {
    const auto root=GetAncestor(foreground,GA_ROOT);
    fg_monitor=reinterpret_cast<uintptr_t>(MonitorFromWindow(root,MONITOR_DEFAULTTONULL));
    static uintptr_t last_queried_monitor = 0;
    static double last_monitor_query_ms = 0.0;
    static double last_logged_refresh_hz = 0.0;
    if (fg_monitor != 0 && (fg_monitor != last_queried_monitor || begin - last_monitor_query_ms >= 5000.0)) {
      const auto dinfo = QueryMonitorDisplayInfo(reinterpret_cast<HMONITOR>(fg_monitor));
      const uint32_t mhz = (dinfo.refresh_hz >= 20.0 && dinfo.refresh_hz <= 1000.0)
          ? static_cast<uint32_t>(std::lround(dinfo.refresh_hz * 1000.0))
          : 0u;
      const bool prev_indirect = current_monitor_indirect.exchange(dinfo.indirect, std::memory_order_relaxed);
      current_monitor_refresh_mhz.store(mhz, std::memory_order_relaxed);
      if (fg_monitor != last_queried_monitor || prev_indirect != dinfo.indirect ||
          std::abs(dinfo.refresh_hz - last_logged_refresh_hz) > 0.5) {
        display_context_changed = true;
        if (native_log) {
          char dmsg[160];
          std::snprintf(dmsg, sizeof(dmsg),
                        "Display context: monitor 0x%llx, indirect %d, refresh %.2f Hz.",
                        static_cast<unsigned long long>(fg_monitor),
                        dinfo.indirect ? 1 : 0, dinfo.refresh_hz);
          native_log(dmsg);
        }
        last_logged_refresh_hz = dinfo.refresh_hz;
      }
      last_queried_monitor = fg_monitor;
      last_monitor_query_ms = begin;
    }
  }
  {
    const std::lock_guard guard(lock);
    if (foreground_usable) {
      const auto root=GetAncestor(foreground,GA_ROOT);
      const auto monitor=fg_monitor ? fg_monitor : reinterpret_cast<uintptr_t>(MonitorFromWindow(root,MONITOR_DEFAULTTONULL));
      current_monitor = monitor;
      refocus_recovery.Context(reinterpret_cast<uintptr_t>(root), monitor);
    }
    if (previous_foreground && !foreground_usable) {
      refocus_recovery.Interrupt();
      char focus_line[128];
      std::snprintf(focus_line,sizeof(focus_line),"Native focus lost: measured reference %.1f FPS.",refocus_recovery.Reference());
      native_log(focus_line);
      smooth_ms=last_real=0;
      cadence.Reset(); recent_cadence.Reset(); sub2_activation.Reset(); ClearBudgetWindow();
      dfg_probe.Reset();
      ResetQueuePacerLocked();
      SetDfgClampState(false, DfgClampProbeTracker::Decision::probing, 0, 0);
    }
    previous_foreground=foreground_usable;
  }
  BeforePresent(foreground_process == GetCurrentProcessId(), begin, native_log);
  inside_native_present = true;
  selected_this_present = false;
  delivered_ratio_this_present = 1.0;
  const auto result = present_original(context, a, b, c);
  const double end = NativeNow();
  inside_native_present = false;
  // Compute runs on Streamline's worker in some integrations. The game
  // remains the only caller that consumes Streamline's present counter.
  thread_local uint64_t previous_presented = 0;
  const auto presented_so_far = native_presented.load();
  const auto reported = presented_so_far - previous_presented;
  previous_presented = presented_so_far;
  static std::mutex delivery_lock;
  static NativeDelivery delivery;
  if (selected_this_present && foreground_process == GetCurrentProcessId()) {
    AfterPresent(end, static_cast<unsigned>(std::min(reported, uint64_t{7})),
                 reported >= 1 && reported <= 6, end - begin + sleep_ms);
    if (sub2::Available()) {
      const auto snapshot=Read();
      const std::lock_guard guard(delivery_lock);
      delivery.Observe(snapshot,end,GetAncestor(foreground,GA_ROOT));
    }
    const bool non_vrr_now = non_vrr_clamp_active.load(std::memory_order_relaxed);
    const bool snap_now = snapped_integer_mult.load(std::memory_order_relaxed) >= 2u;
    if (non_vrr_now || snap_now) {
      const auto query = reflex_state.load();
      const auto frame_id = reflex_frame_id.load();
      bool pacer_draining_now = false;
      bool should_poll = false;
      bool just_seeded = false;
      {
        const std::lock_guard guard(lock);
        smooth_reflex_sleep_ms = smooth_reflex_sleep_ms > 0.0
            ? (0.8 * smooth_reflex_sleep_ms + 0.2 * observed_sleep_ms)
            : observed_sleep_ms;
        pacer_draining_now = queue_pacer.Draining();
        const uint32_t ceil_base_us = CeilRefreshPeriodUs(stats.refresh);
        const bool fast_release = delivered_ratio_this_present <= 1.01 && ceil_base_us > 0 &&
            queue_pacer_limit.load(std::memory_order_relaxed) > ceil_base_us + 200u;
        const uint32_t poll_stride = (pacer_draining_now || fast_release) ? 1u : 2u;
        if (!pacer_cursor_seeded && frame_id) {
          pacer_last_reflex_frame = frame_id;
          pacer_cursor_seeded = true;
          pacer_poll_counter = 0;
          just_seeded = true;
        }
        if (!just_seeded && query && frame_id && have_native_sleep.load()) {
          should_poll = (++pacer_poll_counter >= poll_stride);
          if (should_poll) pacer_poll_counter = 0;
        }
      }
      if (should_poll) {
        static sl::ReflexState pacer_reflex_state{};
        if (query(pacer_reflex_state) == sl::Result::eOk && pacer_reflex_state.latencyReportAvailable) {
          uint64_t newest = pacer_last_reflex_frame;
          uint64_t queue_sum = 0, present_sum = 0, gpu_exec_sum = 0, cpu_work_sum = 0;
          uint32_t count = 0, gpu_exec_count = 0;
          for (const sl::ReflexReport& r : pacer_reflex_state.frameReport) {
            if (r.frameID == 0 || r.frameID <= pacer_last_reflex_frame || r.frameID > frame_id) continue;
            if (r.simStartTime == 0 || r.simEndTime < r.simStartTime ||
                r.presentEndTime <= r.simEndTime || (r.presentEndTime - r.simStartTime) >= 1000000) {
              continue;
            }
            queue_sum += ComputePresentQueueUs(r.simEndTime, r.renderSubmitStartTime,
                                               r.renderSubmitEndTime, r.presentStartTime, r.presentEndTime);
            if (r.presentStartTime > 0 && r.presentEndTime > r.presentStartTime) {
              present_sum += r.presentEndTime - r.presentStartTime;
            }
            if (r.gpuActiveRenderTimeUs > 0 && r.gpuActiveRenderTimeUs < 1000000) {
              gpu_exec_sum += r.gpuActiveRenderTimeUs;
              ++gpu_exec_count;
            } else if (r.gpuRenderStartTime > 0 && r.gpuRenderEndTime > r.gpuRenderStartTime &&
                (r.gpuRenderEndTime - r.gpuRenderStartTime) < 1000000) {
              gpu_exec_sum += r.gpuRenderEndTime - r.gpuRenderStartTime;
              ++gpu_exec_count;
            }
            const uint64_t sim_us = r.simEndTime - r.simStartTime;
            const uint64_t submit_us = (r.renderSubmitStartTime > 0 && r.renderSubmitEndTime > r.renderSubmitStartTime)
                ? (r.renderSubmitEndTime - r.renderSubmitStartTime) : 0ULL;
            cpu_work_sum += std::max(sim_us, submit_us);
            newest = std::max(newest, r.frameID);
            ++count;
          }
          const std::lock_guard guard(lock);
          pacer_last_reflex_frame = newest;
          if (count >= 1u) {
            const double avg_queue_us = static_cast<double>(queue_sum) / static_cast<double>(count);
            const double avg_present_us = static_cast<double>(present_sum) / static_cast<double>(count);
            const double avg_gpu_exec_ms = gpu_exec_count
                ? (static_cast<double>(gpu_exec_sum) / static_cast<double>(gpu_exec_count)) / 1000.0
                : -1.0;
            const double avg_cpu_work_ms = (static_cast<double>(cpu_work_sum) / static_cast<double>(count)) / 1000.0;
            last_present_queue_ms = avg_queue_us / 1000.0;
            last_present_call_ms = avg_present_us / 1000.0;
            last_gpu_exec_ms = avg_gpu_exec_ms;
            if (avg_gpu_exec_ms > 0.0) {
              last_work_period_ms = std::max(avg_gpu_exec_ms, avg_cpu_work_ms);
            } else {
              const double base_period = recent_cadence.Ready() ? recent_cadence.Period() : smooth_ms;
              const double vblank_ms = stats.refresh >= 20.0 ? (1000.0 / stats.refresh) : 0.0;
              const double target_queue_ms = std::max(5.0, vblank_ms);
              last_work_period_ms = std::max(
                  avg_cpu_work_ms,
                  std::max(0.0, base_period - smooth_reflex_sleep_ms -
                                    std::max(0.0, last_present_queue_ms - target_queue_ms)));
            }
            if (non_vrr_now) {
            const double active_ratio = delivered_ratio_this_present;
            const auto out = queue_pacer.Observe(
                non_vrr_now,
                stats.refresh, active_ratio, avg_queue_us);
            queue_pacer_limit.store(out.limit_us, std::memory_order_relaxed);
            if (out.released_now) {
              recent_cadence.Reset();
            }
            if (native_log) {
              char pmsg[192];
              if (out.engaged_now) {
                std::snprintf(pmsg, sizeof(pmsg),
                              "FixedRefreshPacer: engaged (queue %.1f ms, present %.1f ms, held %.2fx, limit %u us).",
                              last_present_queue_ms, last_present_call_ms, out.held_ratio, out.limit_us);
                native_log(pmsg);
              } else if (out.released_now) {
                std::snprintf(pmsg, sizeof(pmsg),
                              "FixedRefreshPacer: released (queue %.1f ms, present %.1f ms, limit %u us).",
                              last_present_queue_ms, last_present_call_ms, out.limit_us);
                native_log(pmsg);
              }
            }
            }
          }
        }
      }
    }
    ApplyNativeCaps(effective_native_target.load());
  } else {
    bool restore=false;
    {
      const std::lock_guard guard(delivery_lock);
      restore=real_cadence_limit.load() || paired_native_target.load();
      const bool dynamic_mode=native_mode.load()!=static_cast<uint32_t>(sl::DLSSGMode::eOff) &&
                              !fixed_integer.load();
      delivery.Stop(dynamic_mode && (foreground_process!=GetCurrentProcessId() || delivery.focus.suspended));
    }
    const bool had_queue_pacer = queue_pacer_limit.exchange(0) != 0;
    const bool had_non_vrr = non_vrr_clamp_active.exchange(false);
    const bool had_snapped = snapped_integer_mult.exchange(0) != 0;
    vrr_follower_active.store(false, std::memory_order_relaxed);
    const bool need_indirect_apply = foreground_usable &&
        current_monitor_indirect.load(std::memory_order_relaxed) &&
        !indirect_reflex_active.load(std::memory_order_relaxed);
    if (effective_native_target.exchange(0) || restore || had_queue_pacer || had_non_vrr || had_snapped ||
        display_context_changed || need_indirect_apply) {
      ApplyNativeCaps(0);
    }
    std::lock_guard guard(lock);
    InvalidateMeter();
    ResetQueuePacerLocked();
    SetDfgClampState(false, DfgClampProbeTracker::Decision::probing, 0, 0);
  }
  static double next_report = 0;
  if (end >= next_report) {
    next_report = end + 5000;
    const auto view = Read();
    const auto ann = sub2::ReadAnnounceTelemetry();
    const auto s2 = sub2::Read();
    bool clamp_diag = false, sub2_latched_diag = false, sub2_probe_diag = false;
    double desired_diag = 0.0, queue_diag_ms = -1.0, present_diag_ms = -1.0;
    double gpu_exec_diag_ms = -1.0, work_diag_ms = -1.0, sleep_diag_ms = 0.0;
    {
      const std::lock_guard guard(lock);
      clamp_diag = dfg_clamp_engaged;
      desired_diag = last_desired_diag;
      sub2_latched_diag = last_sub2_latched_diag;
      sub2_probe_diag = last_sub2_probe_diag;
      queue_diag_ms = last_present_queue_ms;
      present_diag_ms = last_present_call_ms;
      gpu_exec_diag_ms = last_gpu_exec_ms;
      work_diag_ms = last_work_period_ms;
      sleep_diag_ms = smooth_reflex_sleep_ms;
    }
    reflex_report::Summary reflex_summary{};
    {
      static uint64_t diag_reflex_frame = 0;
      static sl::ReflexState diag_reflex_state{};
      const auto query = reflex_state.load();
      const uint64_t now_tick = GetTickCount64();
      const uint64_t last_native_tick = last_native_sleep_tick_ms.load(std::memory_order_relaxed);
      const uint32_t fallback_fid = indirect_fallback_frame_id.load(std::memory_order_relaxed);
      const bool use_fallback_reflex =
          game_reflex_mode_atomic.load(std::memory_order_relaxed) == 0u &&
          fallback_fid != 0u &&
          (last_native_tick == 0u || (now_tick >= last_native_tick && (now_tick - last_native_tick) >= 250u));
      const uint32_t frame_id = use_fallback_reflex
          ? fallback_fid
          : (have_native_sleep.load() ? reflex_frame_id.load() : 0u);
      if (query && frame_id && query(diag_reflex_state) == sl::Result::eOk)
        reflex_summary = reflex_report::Summarize(diag_reflex_state, diag_reflex_frame, frame_id);
    }
    char line[480];
    std::snprintf(line, sizeof(line),
                  "Native mode %u, Dynamic groups %llu, custom phases %llu, native evaluations %llu, resyncs %llu, real %.1f FPS, submitted %.1f FPS, measured %.2fx, pacing target %.2f, native target %u, stock generated %u/%u, native metering %s, native period %.3f ms, refresh %.2f Hz, inferred driver cap %.2f, game state reports %llu, game-reported presents %llu",
                  native_mode.load(), selected_groups.load(), view.phases, native_evaluations.load(), view.rejected, view.real_fps,
                  view.measured ? view.submitted_fps : 0.f, view.measured ? view.multiplier : 0.f,
                  view.pacing_target, view.target, view.stock_count, view.max_generated, view.reflex_driven ? "on" : "off",
                  view.native_period_ms, view.refresh, view.driver_cap, native_state_samples.load(), native_presented.load());
    native_log(line);
    const auto candidate = hsf::candidate::Read();
    char diagnostics[384];
    std::snprintf(diagnostics, sizeof(diagnostics),
                  "PacingHold: requested %.2fx, recovery %s (%llu attempts), native sleep observed %s, last same-thread sleep %.2f ms, candidate dispatches %llu, failures %llu, indirect %d, fg_off_sleeps %llu",
                  view.requested_ratio, view.render_recovery ? "active" : "idle",
                  static_cast<unsigned long long>(view.recovery_trials), reflex_sleep_observed.load() ? "yes" : "no", sleep_ms,
                  static_cast<unsigned long long>(candidate.replacement_dispatches), static_cast<unsigned long long>(candidate.failures),
                  current_monitor_indirect.load(std::memory_order_relaxed) ? 1 : 0,
                  static_cast<unsigned long long>(indirect_fallback_sleeps.load(std::memory_order_relaxed)));
    native_log(diagnostics);
    std::snprintf(diagnostics, sizeof(diagnostics),
                  "DfgClamp: active %d, target %u, max %u->%u, slots %u, clamped %llu/%llu, sub2_active %d (latched %d, probe %d), desired %.3f, reflex_total %.1f ms (game %.1f, gpu %.1f, n=%d), queue %.1f ms (present %.1f, gpu_exec %.1f, work %.1f, sleep %.1f, pacer %u us)",
                  clamp_diag ? 1 : 0, ann.last_target, ann.last_orig_max, ann.last_sent_max, ann.last_slots,
                  static_cast<unsigned long long>(ann.clamped), static_cast<unsigned long long>(ann.total),
                  s2.active ? 1 : 0, sub2_latched_diag ? 1 : 0, sub2_probe_diag ? 1 : 0, desired_diag,
                  reflex_summary.frames ? reflex_summary.total_us / 1000.0 : -1.0,
                  reflex_summary.frames ? reflex_summary.game_us / 1000.0 : -1.0,
                  reflex_summary.frames ? reflex_summary.gpu_us / 1000.0 : -1.0,
                  reflex_summary.frames,
                  queue_diag_ms, present_diag_ms, gpu_exec_diag_ms, work_diag_ms, sleep_diag_ms,
                  queue_pacer_limit.load(std::memory_order_relaxed));
    native_log(diagnostics);
    if (view.measured && view.multiplier<2.f) {
      std::snprintf(diagnostics,sizeof(diagnostics),
                    "Sub-2x: reconstructed %.2f FPS, generated submissions %.2f FPS, native reported generated %.2f FPS (-1 unavailable)",
                    view.reconstructed_fps,view.generated_fps,view.native_generated_fps);
      native_log(diagnostics);
    }
  }
  return result;
}

HMODULE FindCachedModule(const wchar_t* filename, const wchar_t* family) {
  if (!GetModuleHandleW(filename)) return nullptr;
  HMODULE modules[1024]{};
  DWORD bytes = 0;
  if (!K32EnumProcessModules(GetCurrentProcess(), modules, sizeof(modules), &bytes)) return nullptr;
  for (size_t i = 0; i < std::min(std::size(modules), bytes / sizeof(HMODULE)); ++i) {
    wchar_t path[2048]{};
    const auto length = GetModuleFileNameW(modules[i], path, std::size(path));
    if (!length || length >= std::size(path)) continue;
    const wchar_t* basename = std::wcsrchr(path, L'\\');
    if (!basename || _wcsicmp(basename + 1, filename) != 0 || !std::wcsstr(path, family)) continue;
    HMODULE module = nullptr;
    if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS,
                          reinterpret_cast<LPCWSTR>(modules[i]), &module)) return module;
  }
  return nullptr;
}

void InstallProvider(size_t index, HMODULE module, void (*log)(const char*)) {
  if (!module) return;
  const Image* image = nullptr;
  for (const auto& provider : providers)
    if (MatchesHash(module, provider.sha256)) { image = &provider; break; }
  auto* address = image ? reinterpret_cast<uint8_t*>(module) + image->offset : nullptr;
  auto* callback = index == 0 ? OnCompute<0> : OnCompute<1>;
  if (address && !std::memcmp(address, compute_entry, sizeof(compute_entry)) &&
      hooks.Add(index == 0 ? "Bundled DLSS-G phase" : "Cached DLSS-G phase", address,
                reinterpret_cast<void*>(callback), reinterpret_cast<void**>(&compute_original[index]), log)) {
    provider_modules[index] = module;
    if (plugin_module && image == &providers[0]) {
      if (sub2::Install(index, plugin_module, module, log)) {
        verified_provider_ready.store(true, std::memory_order_release);
        log(index == 0 ? "Dynamic Fractional: sub-2x history and submission hooks ready (bundled)."
                       : "Dynamic Fractional: sub-2x history and submission hooks ready (cached).");
      } else
        log("Dynamic Fractional: sub-2x hook group unavailable. Regular Dynamic FG remains available.");
    }
  } else {
    FreeLibrary(module);
    log("DLSS-G provider did not match a supported phase callback");
  }
}

void UpdateProviders(void (*log)(const char*)) {
  if (!provider_modules[0]) {
    const HMODULE seen = GetModuleHandleW(L"nvngx_dlssg.dll");
    if (seen && seen != rejected_bundled_provider) {
      HMODULE bundled = nullptr;
      if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS,
                             reinterpret_cast<LPCWSTR>(seen), &bundled)) {
        InstallProvider(0, bundled, log);
        if (!provider_modules[0]) rejected_bundled_provider = seen;
      }
    }
  }
  if (!provider_modules[1])
    InstallProvider(1, FindCachedModule(L"160_E658700.bin", L"\\dlssg\\versions\\"), log);
}

void TryInstall(void (*log)(const char*)) {
  // The driver may load the exact same pinned plugin with an OTA filename.
  // Match its model family because several unrelated plugins share that name.
  HMODULE sl = FindCachedModule(L"1B0_E658703.dll", L"\\sl_dlss_g_0\\versions\\");
  const bool cached = sl != nullptr;
  if (!sl) {
    if (bundled_plugin_rejected.load(std::memory_order_acquire)) return;
    if (!GetModuleHandleExW(0, plugin.name, &sl)) return;
  }
  auto* selector = reinterpret_cast<uint8_t*>(sl) + plugin.offset;
  auto* present = reinterpret_cast<uint8_t*>(sl) + 0x46850;
  native_log = log;
  if (!MatchesHash(sl, plugin.sha256) ||
      std::memcmp(selector, select_entry, sizeof(select_entry)) ||
      std::memcmp(present, present_entry, sizeof(present_entry))) {
    FreeLibrary(sl);
    if (!cached) {
      bundled_plugin_rejected.store(true, std::memory_order_release);
      log("Dynamic Fractional: bundled sl.dlss_g.dll is not the verified build; waiting for driver-cached plugin.");
    } else {
      refused = true;
      log("Dynamic Fractional: unsupported or modified cached DLL; using stock NVIDIA Dynamic.");
    }
    return;
  }
  if (!hooks.Add("Streamline fractional selector", selector, reinterpret_cast<void*>(OnSelect), reinterpret_cast<void**>(&select_original), log) ||
      !hooks.Add("Native Streamline Present", present, reinterpret_cast<void*>(OnNativePresent), reinterpret_cast<void**>(&present_original), log)) {
    hooks.RemoveAll(log);
    FreeLibrary(sl);
    refused = true;
    log("Dynamic Fractional: unsupported or modified DLL; using stock NVIDIA Dynamic.");
    return;
  }
  plugin_module = sl;
  installed = true;
  hooks.Add("Native DLSS-G options", reinterpret_cast<uint8_t*>(sl) + 0x5a220,
            reinterpret_cast<void*>(OnNativeOptions), reinterpret_cast<void**>(&options_original), log);
  hooks.Add("Native DLSS-G state", reinterpret_cast<uint8_t*>(sl) + 0x5a1c0,
            reinterpret_cast<void*>(OnNativeState), reinterpret_cast<void**>(&state_original), log);
  log(cached ? "Dynamic Fractional: pinned selector installed on the driver-cached Streamline FG plugin."
             : "Dynamic Fractional: pinned selector installed on the bundled Streamline FG plugin.");
}

}  // namespace

bool InstallNative(void (*log)(const char*)) {
  if (!installed && !refused) TryInstall(log);
  if (installed && (!reflex_options_original || !reflex_sleep_original || !reflex_state.load() || !pcl_set_marker_original) && !refused) {
    const auto interposer = GetModuleHandleW(L"sl.interposer.dll");
    const auto get_feature = interposer ? reinterpret_cast<PFun_slGetFeatureFunction*>(
        GetProcAddress(interposer, "slGetFeatureFunction")) : nullptr;
    void* function = nullptr;
    if (!reflex_options_original && get_feature && get_feature(sl::kFeatureReflex, "slReflexSetOptions", function) == sl::Result::eOk && function)
      hooks.Add("Native Reflex options", function, reinterpret_cast<void*>(OnNativeReflexOptions),
                reinterpret_cast<void**>(&reflex_options_original), log);
    function = nullptr;
    if (!reflex_sleep_original && get_feature && get_feature(sl::kFeatureReflex, "slReflexSleep", function) == sl::Result::eOk && function)
      hooks.Add("Native Reflex sleep measurement", function, reinterpret_cast<void*>(OnNativeReflexSleep),
                reinterpret_cast<void**>(&reflex_sleep_original), log);
    function=nullptr;
    if (!reflex_state.load() && get_feature &&
        get_feature(sl::kFeatureReflex,"slReflexGetState",function)==sl::Result::eOk && function)
      reflex_state=reinterpret_cast<PFun_slReflexGetState*>(function);
    function = nullptr;
    if (!pcl_set_marker_original && get_feature &&
        get_feature(sl::kFeaturePCL, "slPCLSetMarker", function) == sl::Result::eOk && function)
      hooks.Add("Native PCL marker FG-OFF sleep", function, reinterpret_cast<void*>(OnNativePCLSetMarker),
                reinterpret_cast<void**>(&pcl_set_marker_original), log);
  }
  if (installed) UpdateProviders(log);
  return refused || (provider_modules[1] && saw_supported_compute.load());
}

#ifdef NATIVE_PROVIDER_PROBE
void ProbeProviders(void (*log)(const char*)) {
  if (!probe_log) probe_log = log;
  UpdateProviders(log);
  static ULONGLONG last_report = 0;
  const auto now = GetTickCount64();
  if (now - last_report < 3000) return;
  last_report = now;
  for (size_t i = 0; i < std::size(provider_modules); ++i) {
    if (!provider_modules[i]) continue;
    char line[256];
    std::snprintf(line, sizeof(line),
                  "%s FG provider. Compute calls %llu. Valid phase evaluations by requested generated count 1/2/3/4/5: %llu/%llu/%llu/%llu/%llu",
                  i == 0 ? "Bundled" : "Cached", probe_calls[i].load(), probe_counts[i][1].load(),
                  probe_counts[i][2].load(), probe_counts[i][3].load(), probe_counts[i][4].load(),
                  probe_counts[i][5].load());
    log(line);
  }
}
#endif

void Configure(uint32_t target, bool vendor_dynamic, bool reset) {
  std::lock_guard guard(lock);
  if (vendor_dynamic && stats.vendor_dynamic && confirmed_driver_cap.RaiseDensity(stats.target,target)) {
    retained_cap.Reset();
    refresh_cap_restored = false;
    driver_pacing.Reset();
    stats.driver_cap=0;
    dfg_probe.Reset();
    SetDfgClampState(false, DfgClampProbeTracker::Decision::probing, 0, 0);
  }
  if (reset || !vendor_dynamic || stats.target!=target) startup_pair.Reset();
  const auto paired=paired_native_target.load();
  const bool density_change=!reset && vendor_dynamic && stats.vendor_dynamic &&
      target!=stats.target && target>paired*.5f && target<paired &&
      static_cast<sl::DLSSGMode>(native_mode.load())==sl::DLSSGMode::eDynamic;
  if (density_change) {
    sub2_activation.TargetChanged(target<stats.target);
    stats.target=target;
    stats.measured=false;
    stats.pacing_target=0;
    sub2_probe.Reset();
    sub2::EndMeasurement();
    ClearBudgetWindow();
    InvalidateMeter();
    return;
  }
  if (!target) {
    cap_refresh = 0;
    confirmed_driver_cap.Reset();
    refresh_cap_restored = false;
    effective_native_target = 0;
    inferred_native_target = false;
    driver_pacing.Reset();
    dfg_probe.Reset();
    SetDfgClampState(false, DfgClampProbeTracker::Decision::probing, 0, 0);
  }
  if (reset || target != stats.target || vendor_dynamic != stats.vendor_dynamic) {
    const bool configuration_changed = target != stats.target || vendor_dynamic != stats.vendor_dynamic;
    // Keep the warm-up hint through FG off/on at the same target.
    if (target && target != resume_sub2_target) resume_sub2_target = 0;
    if (reset || !vendor_dynamic || !stats.vendor_dynamic) sub2_activation.Reset();
    else if (target!=stats.target) sub2_activation.TargetChanged(target<stats.target);
    ClearPairs();
    ClearBudgetWindow();
    cadence.Reset();
    recent_cadence.Reset();
    last_throughput = {};
    if (reset || configuration_changed) {
      dfg_probe.Reset();
      ResetQueuePacerLocked();
      SetDfgClampState(false, DfgClampProbeTracker::Decision::probing, 0, 0);
    }
    if (configuration_changed) {
      budget.Reset();
      driver_pacing.Reset();
      render_recovery.StopTrial();
      proven_pacing.Reset();
      stats.render_recovery = false;
      stats.budget_ceiling = 0;
      stats.pacing_target = stats.refresh = stats.native_period_ms = stats.requested_ratio = stats.driver_cap = 0;
      stats.max_generated = 0;
      stats.reflex_driven = false;
    }
    armed = false;
    resume_at = now + (configuration_changed ? 150.0 : std::clamp(smooth_ms, 16.0, 50.0));
    if (!target || !vendor_dynamic) {
      dfg_probe.Reset();
      ResetQueuePacerLocked();
      SetDfgClampState(false, DfgClampProbeTracker::Decision::probing, 0, 0);
      smooth_ms = last_real = window_start = 0;
      last_measurement = 0;
      real = generated = 0;
      gap_count = 0;
      stats.measured = false;
      window_valid = true;
    }
  }
  stats.target = target;
  stats.vendor_dynamic = vendor_dynamic;
}

void BeforePresent(bool usable, double now_ms, void (*log)(const char*)) {
  bool try_install = false;
  {
    std::lock_guard guard(lock);
    now = now_ms;
    armed = usable && stats.vendor_dynamic && stats.target && installed;
    if (!armed) {
      ClearPairs();
      cadence.Reset();
      recent_cadence.Reset();
      SetDfgClampState(false, DfgClampProbeTracker::Decision::probing, 0, 0);
    }
    if (usable && stats.vendor_dynamic && !installed && !refused && now >= next_check) {
      next_check = now + 1000;
      try_install = true;
    }
  }
  // Loading a trampoline may involve a thread already inside the other hook.
  if (try_install) {
    TryInstall(log);
    std::lock_guard guard(lock);
    armed = usable && stats.vendor_dynamic && stats.target && installed;
  }
}

void AfterPresent(double now_ms, unsigned submitted, bool valid, double sync_ms) {
  std::lock_guard guard(lock);
  if (!stats.target || !stats.vendor_dynamic) return;
  const double gap = last_real > 0 ? now_ms - last_real : 0;
  last_real = now_ms;
  if (gap > 0 && gap < 125) {
    if (!armed) {
      cadence.Reset();
      recent_cadence.Reset();
      if (!stats.vendor_dynamic) sub2_activation.Reset();
    } else {
      cadence.Observe(gap);
      recent_cadence.Observe(gap);
      sub2_activation.Observe(gap,sync_ms);
    }
    smooth_ms = smooth_ms > 0 ? 0.95 * smooth_ms + 0.05 * std::clamp(gap, 0.6 * smooth_ms, 1.4 * smooth_ms) : gap;
    if (gap_count < gaps.size()) gaps[gap_count++] = static_cast<float>(gap);
  } else if (gap >= 125) {
    if (gap>=500) refocus_recovery.Interrupt();
    ClearPairs();
    cadence.Reset();
    recent_cadence.Reset();
    sub2_activation.Reset();
    resume_at = now_ms + 150;
    smooth_ms = 0;
  }
  if (SampleSub2(now_ms,gap,submitted,valid,sync_ms)) return;
  SampleBudget(now_ms, gap, submitted, valid, sync_ms);
  stats.active = armed && last_phase > 0 && now_ms - last_phase < 1100;
  if (window_start == 0) {
    window_start = now_ms;
    ClearMeterWindow();
    return;
  }
  ++real;
  if (valid && submitted >= 1 && submitted <= 6) {
    generated += submitted - 1;
    ++reported_counts[submitted];
  } else {
    window_valid = false;
    InvalidateMeter();
  }
  const double elapsed = now_ms - window_start;
  if (elapsed < 1000) return;
  stats.real_fps = static_cast<float>(1000 * real / elapsed);
  const uint32_t frac_hundredths = VerifiedHundredths();
  const uint32_t int_hundredths = frac_hundredths ? 0u : VerifiedWindowInteger();
  if (frac_hundredths) {
    PublishFractionalMeter(frac_hundredths, stats.real_fps);
    PublishSyncIntegerMeter(0, 0);
  } else if (int_hundredths) {
    PublishFractionalMeter(0);
    PublishSyncIntegerMeter(int_hundredths, stats.real_fps);
  } else {
    PublishFractionalMeter(0);
    PublishSyncIntegerMeter(0, 0);
  }
  ClearMeterWindow();
  if (window_valid && real > 0) {
    stats.generated_fps = static_cast<float>(1000 * generated / elapsed);
    stats.submitted_fps = stats.real_fps + stats.generated_fps;
    stats.reconstructed_fps=0;
    stats.native_generated_fps=stats.generated_fps;
    stats.multiplier = 1.f + static_cast<float>(generated) / static_cast<float>(real);
    stats.measured = true;
    last_measurement = now_ms;
  } else if (now_ms - last_measurement > 1250) {
    stats.measured = false;
  }
  if (gap_count) {
    auto percentile = gaps.begin() + gap_count * 95 / 100;
    std::nth_element(gaps.begin(), percentile, gaps.begin() + gap_count);
    stats.real_p95_ms = *percentile;
  }
  gap_count = 0;
  real = generated = 0;
  window_start = now_ms;
  window_valid = true;
}

void Stop(bool exiting, void (*log)(const char*)) {
  sub2::SetDfgMaxClamp(false);
  queue_pacer_limit.store(0, std::memory_order_relaxed);
  non_vrr_clamp_active.store(false, std::memory_order_relaxed);
  snapped_integer_mult.store(0, std::memory_order_relaxed);
  vrr_follower.Reset();
  vrr_follower_active.store(false, std::memory_order_relaxed);
  Configure(0, false, true);
  sub2::Stop(exiting,log);
  if (exiting) return;
  hooks.RemoveAll(log);
  for (auto& module : provider_modules) {
    if (module) FreeLibrary(module);
    module = nullptr;
  }
  if (plugin_module) FreeLibrary(plugin_module);
  plugin_module = nullptr;
  installed = false;
  std::lock_guard guard(lock);
  ratio_meter.Close();
  rate_meter.Close();
  integer_meter.Close();
  retained_cap.Reset();
  recent_cadence.Reset();
  ResetQueuePacerLocked();
  driver_pacing.Reset();
  render_recovery = {};
  proven_pacing.Reset();
  refocus_recovery.Clear();
}

Stats Read() {
  std::lock_guard guard(lock);
  return stats;
}

}  // namespace hsf::fractional


