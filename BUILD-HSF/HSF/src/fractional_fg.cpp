#include "fractional_fg.h"
#include "hook_patch.h"
#include "generation_budget.h"
#include "pacing_policy.h"
#include "sub2_history.h"
#include "sub2_activation.h"
#include "sub2_pacing_probe.h"
#include "dfg_clamp_policy.h"

#include <windows.h>
#include <bcrypt.h>
#include <psapi.h>

#include <sl.h>
#include <sl_dlss_g.h>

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

namespace hsf::fractional {
namespace {

using Select = void (*)(void*, uint32_t*);
using Compute = uint32_t (*)(void*, uint8_t);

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

struct Pair {
  uint32_t count = 0;
  std::array<float, 5> phases{};
  bool changed_phase = false;
};

std::mutex lock;
hookpatch::HookSet hooks;
Select select_original = nullptr;
Compute compute_original[2]{};
HMODULE provider_modules[2]{}, plugin_module = nullptr;
void (*native_log)(const char*) = nullptr;

std::array<Pair, 8> pending{};
struct FramePhases {
  void* owner = nullptr;
  uint64_t id = 0;
  Pair pair{};
  uint32_t next = 1;
};
std::array<FramePhases, 128> keyed_phases{};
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
uint64_t native_output = 0;
RenderCadence cadence;
RecentCadence recent_cadence;
Sub2Activation sub2_activation;
DriverPacingInterval driver_pacing;
double cap_refresh = 0;
InferredDriverCap confirmed_driver_cap;
RetainedDriverCap retained_cap;
uintptr_t current_monitor = 0;
uint64_t reflex_config_epoch = 0, seen_reflex_config_epoch = 0;
uint32_t game_reflex_mode = 0, game_reflex_limit_us = 0;
bool game_reflex_known = false;
bool inferred_reflex_cap_applied = false;
bool previous_foreground = false;
std::atomic<bool> current_monitor_indirect{false}, current_foreground{false}, non_vrr_clamp_active{false};
std::atomic<uint32_t> current_monitor_refresh_mhz{0}, queue_pacer_limit{0}, snapped_integer_mult{0};
std::atomic<bool> vrr_follower_active{false};
std::atomic<uint64_t> sync_integer_tick{0}, fg_off_sleep_count{0};
thread_local double delivered_ratio_this_present = 1.0;

uint32_t LimitToOutput(uint32_t requested) {
  const auto limit = confirmed_driver_cap.Value() ? confirmed_driver_cap.Value()
                                                  : static_cast<uint32_t>(std::lround(cap_refresh));
  return limit ? std::min(requested, limit) : requested;
}

bool window_valid = true;
bool refresh_cap_restored = false;
bool dfg_clamp_engaged = false;
DfgClampProbeTracker dfg_probe;
FixedRefreshQueuePacer queue_pacer;
VrrIntegerFollower vrr_follower;
double vrr_toggle_last_poll_ms = -1000.0;
bool vrr_toggle_cached = true;

bool ReadVrrFollowerToggle(double /*now_ms*/) {
  return true;
}
uint32_t helper_drain_high = 0, helper_drain_polls = 0, helper_drain_cooldown = 0, helper_drain_limit_us = 0;
double last_present_queue_ms = -1.0, last_present_call_ms = -1.0;
double last_gpu_exec_ms = -1.0, last_work_period_ms = -1.0, smooth_reflex_sleep_ms = 0.0;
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
unsigned last_dynamic_integer = 0;
GenerationBudget budget;
RenderPacingRecovery render_recovery;
#ifdef HSF_DLSSG_HELPER
// The game sleeps on the helper's Reflex thread. A density-only recovery
// cannot release that native cadence and repeatedly cuts output instead.
constexpr bool try_render_recovery = false;
// Out-of-process helper swapchains always compose through DWM (non-VRR
// fixed refresh) even on VRR-enabled TVs; engaging DfgClamp immediately
// avoids 1,700+ frame DfgBasicMode stalls when GITC or timing jitter is active.
constexpr bool helper_fixed_refresh = true;
#else
constexpr bool try_render_recovery = true;
constexpr bool helper_fixed_refresh = false;
#endif
double helper_unblock_probe_period_ms = 0.0;
uint32_t helper_unblock_probe_frames = 0;
double helper_internal_cap_ms = 0.0;
StartupPairGuard startup_pair;
ProvenPacingPoint proven_pacing;
ThroughputSample last_throughput;
double budget_start = 0, budget_time = 0, budget_work = 0, budget_wait = 0, budget_ratios = 0;
uint32_t budget_real = 0, budget_output = 0;
sub2::Counts sub2_latest, sub2_window;
double sub2_window_started = 0;
uint64_t sub2_native_generated = 0, sub2_native_reports = 0;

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
  if (!inferred_reflex_cap_applied && !dfg_clamp_engaged &&
      !confirmed_driver_cap.Value() && !refresh_cap_restored &&
      !driver_pacing.RefreshCapConfirmed() && stats.reflex_driven && stats.refresh >= 20.0) {
    driver_pacing.ObserveFullRefreshThroughput(stats.refresh, last_throughput, stats.reflex_driven);
  }
  if (DfgClampHonored(dfg_clamp_engaged, stats.stock_count)) {
    proven_pacing.Reset();
    render_recovery = {};
  } else {
    proven_pacing.Observe(last_throughput, stats.pacing_target, stats.reflex_driven);
    if (try_render_recovery) {
      render_recovery.Observe(last_throughput, stats.pacing_target, stats.reflex_driven);
    }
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
    integer_meter.Publish(L"Local\\NativeFractionalDLSSG.Verified.v3.%lu", sample);
  } else if (sync_integer_tick.exchange(0, std::memory_order_relaxed) != 0) {
    integer_meter.Publish(L"Local\\NativeFractionalDLSSG.Verified.v3.%lu", 0);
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
  if (!stats.active || !window_valid || !real || changed_groups < 2 || reported_counts[1] != 0) return 0;
  uint32_t matched_sizes = 0, extra_completed = 0, extra_reported = 0;
  SummarizeMeterWindow(matched_sizes, extra_completed, extra_reported);
  // An async worker may complete up to two groups across a measurement boundary.
  if (matched_sizes < 2 || extra_completed > 2 || extra_reported > 2) return 0;
  const auto hundredths = 100 + (100 * generated + real / 2) / real;
  return hundredths % 100 ? hundredths : 0;
}

uint32_t VerifiedWindowInteger() {
  uint32_t matched_sizes = 0, extra_completed = 0, extra_reported = 0;
  SummarizeMeterWindow(matched_sizes, extra_completed, extra_reported);
  return VerifiedSyncIntegerHundredths(stats.active, window_valid, real, generated,
                                       extra_completed, extra_reported, stats.requested_ratio);
}

bool SampleSub2(double now_ms, double gap, unsigned native_count, bool valid, double sync_ms) {
  const auto current = sub2::Read();
  if (!current.active) {
    if (sub2_latest.active) {
      sub2_latest = {};
      stats.measured = false;
      window_start = 0;
      ClearBudgetWindow();
      InvalidateMeter();
    }
    return false;
  }
  if (!sub2_latest.active || current.epoch != sub2_latest.epoch) {
    sub2_latest = sub2_window = current;
    sub2_window_started = now_ms;
    sub2_native_generated = sub2_native_reports = 0;
    real = generated = 0;
    native_output = 0;
    window_start = 0;
    stats.measured = false;
    ClearBudgetWindow();
    InvalidateMeter();
    return true;
  }
  const auto actual_real = static_cast<unsigned>(current.real - sub2_latest.real);
  const auto actual_generated = static_cast<unsigned>(current.generated - sub2_latest.generated);
  SampleBudget(now_ms, gap, actual_real + actual_generated, current.rejected == sub2_latest.rejected,
               sync_ms, actual_real, true);
  if (current.phase_changes != sub2_latest.phase_changes) {
    last_phase = now_ms;
    stats.phases += current.phase_changes - sub2_latest.phase_changes;
  }
  sub2_latest = current;
  if (valid && native_count > 0) {
    ++sub2_native_reports;
    sub2_native_generated += native_count - 1;
  }
  stats.active = armed && last_phase > 0 && now_ms - last_phase < 1100;
  const double elapsed = now_ms - sub2_window_started;
  if (elapsed < 1000) return true;
  const auto submitted_real = current.real - sub2_window.real;
  const auto submitted_generated = current.generated - sub2_window.generated;
  if (submitted_real && current.rejected == sub2_window.rejected) {
    stats.real_fps = static_cast<float>(1000 * submitted_real / elapsed);
    stats.generated_fps = static_cast<float>(1000 * submitted_generated / elapsed);
    stats.submitted_fps = stats.real_fps + stats.generated_fps;
    stats.multiplier = 1.f + static_cast<float>(submitted_generated) / submitted_real;
    stats.reconstructed_fps = static_cast<float>(1000 * (current.reconstructed - sub2_window.reconstructed) / elapsed);
    stats.native_generated_fps = sub2_native_reports
        ? static_cast<float>(1000 * sub2_native_generated / elapsed)
        : -1.f;
    stats.completion_meter = true;
    stats.measured = true;
    last_measurement = now_ms;
    sub2_probe.Observe(stats.real_fps, stats.submitted_fps, now_ms);
    const auto hundredths = 100 + static_cast<uint32_t>((100 * submitted_generated + submitted_real / 2) / submitted_real);
    if (stats.active && current.phase_changes - sub2_window.phase_changes >= 2 && (hundredths % 100) != 0) {
      PublishFractionalMeter(hundredths, stats.real_fps);
      PublishSyncIntegerMeter(0, 0);
    } else if (stats.active && hundredths == 200 && std::abs(stats.requested_ratio - 2.0f) <= 0.08f) {
      PublishFractionalMeter(0);
      PublishSyncIntegerMeter(200, stats.real_fps);
    } else {
      PublishFractionalMeter(0);
      PublishSyncIntegerMeter(0, 0);
    }
  } else {
    stats.measured = false;
    PublishFractionalMeter(0);
    PublishSyncIntegerMeter(0, 0);
  }
  if (gap_count) {
    auto percentile = gaps.begin() + gap_count * 95 / 100;
    std::nth_element(gaps.begin(), percentile, gaps.begin() + gap_count);
    stats.real_p95_ms = *percentile;
    gap_count = 0;
  }
  sub2_window = current;
  sub2_window_started = now_ms;
  sub2_native_generated = sub2_native_reports = 0;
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
  helper_unblock_probe_period_ms = 0.0;
  helper_unblock_probe_frames = 0;
  helper_internal_cap_ms = 0.0;
  helper_drain_high = helper_drain_polls = helper_drain_cooldown = helper_drain_limit_us = 0;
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
  sub2_activation.Reset();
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
  std::lock_guard guard(lock);
  if (!output) return;
  // Fields of the pinned Streamline selector's argument block. Keep the
  // vendor's Reflex ownership, limiter settings and timing fields intact.
  float vendor_target = 0, refresh = 0;
  uint64_t native_period_us = 0;
  std::memcpy(&vendor_target, output + 12, sizeof(vendor_target));
  std::memcpy(&native_period_us, output + 14, sizeof(native_period_us));
  std::memcpy(&refresh, output + 18, sizeof(refresh));
  const bool compute_ready = saw_supported_compute.load(std::memory_order_acquire) ||
                             verified_provider_ready.load(std::memory_order_acquire) ||
                             (installed.load(std::memory_order_acquire) && sub2::Available());
  if (!armed || !compute_ready) {
    delivered_ratio_this_present = ActivePacerRatio(false, 0.0, output[0] + 1u);
    return;
  }
  if (sub2::Available()) sub2::BindSubmissionOwner(context);
  if (sub2::Available() && resume_sub2_target == stats.target && now < resume_at) {
    output[0] = output[1] = 0;
    output[2] = static_cast<uint8_t>(output[7]) == 0 ? 1u : 0u;
    delivered_ratio_this_present = 1.0;
    return;
  }
  if (now < resume_at || smooth_ms <= 0) {
    delivered_ratio_this_present = ActivePacerRatio(false, 0.0, output[0] + 1u);
    return;
  }

  const bool clamp_was_active = dfg_clamp_engaged;
  if (seen_reflex_config_epoch != reflex_config_epoch) {
    seen_reflex_config_epoch = reflex_config_epoch;
    if (!retained_cap.MatchesReflex(game_reflex_mode, game_reflex_limit_us, game_reflex_known)) {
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

  if (std::isfinite(refresh) && refresh >= 20 && refresh <= 1000) {
    if ((cap_refresh > 0 && std::abs(cap_refresh - refresh) > .5) ||
        retained_cap.InvalidatedByDisplay(current_monitor, refresh)) {
      const bool had_retained = retained_cap.Valid();
      retained_cap.Reset();
      confirmed_driver_cap.Reset();
      refresh_cap_restored = false;
      if (cap_refresh > 0) sub2_activation.Reset();
      driver_pacing.Reset();
      proven_pacing.Reset();
      stats.driver_cap = 0;
      dfg_probe.Reset();
      ResetQueuePacerLocked();
      SetDfgClampState(false, DfgClampProbeTracker::Decision::probing, 0, 0);
      if (had_retained && native_log) native_log("DfgClamp: display or refresh changed; re-probing native cap.");
    }
    cap_refresh = refresh;

    if (!confirmed_driver_cap.Value() && !refresh_cap_restored && !driver_pacing.RefreshCapConfirmed() &&
        stats.reflex_driven &&
        retained_cap.Matches(current_monitor, refresh, game_reflex_mode, game_reflex_limit_us, game_reflex_known)) {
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

    if (!inferred_reflex_cap_applied && !clamp_was_active &&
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
        retained_cap.Save(current_monitor, refresh, game_reflex_mode, game_reflex_limit_us, game_reflex_known,
                          stats.driver_cap, stats.target, true);
      } else if (driver_pacing.RefreshCapConfirmed() ||
                 ((monitor_indirect || helper_fixed_refresh) && !retained_cap.Valid())) {
        retained_cap.Save(current_monitor, refresh, game_reflex_mode, game_reflex_limit_us, game_reflex_known,
                          refresh, stats.target, false);
      }
    }
  }

  const auto target = static_cast<float>(PacingTarget(LimitToOutput(stats.target), vendor_target, refresh));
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
    delivered_ratio_this_present = 1.0;
    sub2::EndMeasurement();
    return;
  }

  const auto inferred_cap = confirmed_driver_cap.Value();
  const bool wait_bound = last_period > 0 && last_throughput.wait_ms >= .60 * last_period;
  const bool recomputed_refresh_cap = refresh_cap_restored || driver_pacing.RefreshCapConfirmed() || monitor_indirect || helper_fixed_refresh;
  if (sub2::Available() && armed && stats.reflex_driven) {
    if (dfg_clamp_engaged) {
      sub2::SetDfgMaxClamp(true);
    } else {
      const auto decision = dfg_probe.Observe(
          inferred_cap != 0, recomputed_refresh_cap, refresh, native_period_us,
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
  const bool non_vrr_active = dfg_clamp_engaged && recomputed_refresh_cap && (inferred_cap == 0);
  non_vrr_clamp_active.store(non_vrr_active, std::memory_order_relaxed);
  if (!non_vrr_active && (queue_pacer.Active() || queue_pacer_limit.load(std::memory_order_relaxed))) {
    ResetQueuePacerLocked();
  }

  // Observe the actual cadence of real frames.
  const bool paired = cadence.Ready() && std::abs(target * cadence.Period() / 1000. - 2.) < .005;
  const bool stable = steady || paired;
  const bool sub2_ready = sub2::Available() && sub2_activation.Ready();
  double sub2_demand = sub2_ready ? sub2_activation.Desired(target, stats.reflex_driven) : 0;
  if (std::abs(sub2_demand - 2.) < .005) sub2_demand = 2.;
  const bool retained = sub2_ready && sub2_activation.Update(sub2_demand, target);
  const double transition_ms = (dfg_clamp_engaged && recent_cadence.Ready()) ? recent_cadence.Period() : smooth_ms;
  const double effective_period_ms = stable ? cadence.Period() : transition_ms;
  double desired = retained ? std::clamp(sub2_demand, 1., 2.) : target * effective_period_ms / 1000.;
  if (non_vrr_active && last_work_period_ms > 0.0 && refresh >= 20.0) {
    const double engage_ms = std::max(10.0, 2000.0 / refresh);
    const double queue_ms = last_present_queue_ms > 0.0 ? last_present_queue_ms : 0.0;
    const double pacer_ms = static_cast<double>(queue_pacer_limit.load(std::memory_order_relaxed)) / 1000.0;
    const bool queue_pressure = queue_pacer.Draining() || queue_ms > engage_ms;
    bool allow_unblock = true;
    if constexpr (helper_fixed_refresh) {
      if (!monitor_indirect) {
        // On physical displays in the out-of-process helper, Reflex GPU span
        // includes cross-process fence wait + DLSS-G work and the non-draining
        // pacer is disabled; only run UnblockedWorkDesired on real queue pressure.
        (void)pacer_ms;
        allow_unblock = queue_pressure;
      }
    }
    if (allow_unblock) {
      const double unblocked = UnblockedWorkDesired(
          desired, effective_period_ms, target, last_work_period_ms,
          smooth_reflex_sleep_ms, queue_ms, engage_ms, queue_pacer.Draining());
      desired = ClampUnblockedDesiredForActiveBand(
          desired, unblocked, retained || sub2_probe.Active());
      if (retained) desired = std::clamp(desired, 1.0, 2.0);
    }
  }
  if (stable && std::abs(desired - 2.) < .005) desired = 2.;
  stats.sub2_cadence_ms = static_cast<float>(sub2_activation.Period());
  stats.sub2_reference_ms = static_cast<float>(sub2_activation.Reference());
  stats.sub2_demand = static_cast<float>(sub2_demand);
  stats.sub2_latched = retained;

  const bool vrr_follower_enabled = ReadVrrFollowerToggle(now);
  const bool eligible_vrr_follower = vrr_follower_enabled;
  const bool can_probe = !eligible_vrr_follower && sub2::Available() && stats.reflex_driven && dfg_clamp_engaged;
  const bool metered_2x = matching_group && native_slots == 2 && (stats.vendor_dynamic || confirmed_driver_cap.Value());
  if (retained || eligible_vrr_follower) sub2_probe.Reset();
  else sub2_probe.Select(target, ratio, desired, can_probe && (sub2_probe.Active() || (metered_2x && paced_group)), now);

  last_desired_diag = desired;
  last_sub2_latched_diag = retained;
  last_sub2_probe_diag = sub2_probe.Active();
  const double whole = std::round(desired);
  if (!eligible_vrr_follower &&
      ShouldDeferUnstableSub2(sub2::Available(), stable, retained, clamp_was_active, desired)) {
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
  static uint32_t helper_prev_snap = 0u;
  static double helper_probe_cooldown_until_ms = 0.0;
  static double helper_last_drop_ms = 0.0;
  static double helper_cooldown_span_ms = 8000.0;
  if constexpr (helper_fixed_refresh) {
    if (now < helper_last_drop_ms) {
      helper_prev_snap = 0u;
      helper_probe_cooldown_until_ms = 0.0;
      helper_last_drop_ms = 0.0;
      helper_cooldown_span_ms = 8000.0;
    }
    if (cur_snap >= 3u && helper_prev_snap < 3u) {
      // Just stepped up to 3x+: hold steady without bouncing back down immediately.
      if (helper_last_drop_ms > 0.0 && (now - helper_last_drop_ms) < 5000.0) {
        helper_cooldown_span_ms = std::min(30000.0, helper_cooldown_span_ms * 1.5);
      } else {
        helper_cooldown_span_ms = 8000.0;
      }
      helper_probe_cooldown_until_ms = now + helper_cooldown_span_ms;
    } else if (cur_snap <= 2u && helper_prev_snap >= 3u) {
      helper_last_drop_ms = now;
    } else if (cur_snap <= 2u && helper_last_drop_ms > 0.0 && (now - helper_last_drop_ms) > 5000.0) {
      // Stayed cleanly at 2x after drop: reset backoff.
      helper_cooldown_span_ms = 8000.0;
    }
    helper_prev_snap = cur_snap;
  }
  const bool helper_probe_allowed = helper_fixed_refresh && cur_snap >= 3u &&
      now >= helper_probe_cooldown_until_ms &&
      effective_period_ms > 1.0 && smooth_reflex_sleep_ms > 0.25 * effective_period_ms;
  const double helper_uncapped_ms = helper_probe_allowed
      ? std::max(1.0, effective_period_ms - smooth_reflex_sleep_ms) : 0.0;
  const double uncapped_ratio_snap = (helper_uncapped_ms > 0.0 && vrr_target_out > 1.0)
      ? (vrr_target_out * helper_uncapped_ms / 1000.0)
      : ((!helper_fixed_refresh && cur_snap >= 2u && last_work_period_ms > 0.5 && smooth_reflex_sleep_ms > 0.5 && vrr_target_out > 1.0)
          ? (vrr_target_out * last_work_period_ms / 1000.0) : 0.0);
  const bool snap_release_sub2 = (cur_snap == 2u && sub2::Available() && uncapped_ratio_snap > 0.05 && uncapped_ratio_snap < 1.70);
  const bool allow_sub2 = retained || snap_release_sub2 || (sub2::Available() && stable && sub2_probe.Active());
  if (!allow_sub2 && steady && std::abs(whole - desired) <= .035) desired = whole;

  const bool stock_skipped = output[0] == 0;
  if (stock_skipped) {
    ++stats.native_skips;
    // Reflex can choose 1x on isolated frames of a steady, externally
    // locked game, and DfgClamp forces maxMultiplier=1 which reports 1x.
    // When Pure-Integer VRR Follower is active, let VrrIntegerFollower own 1x/2x..6x
    // decisions with hysteresis instead of dropping to 1x on every unsteady frame
    // (e.g. post-loading shader/streaming hitches when DfgClamp has not engaged).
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
    delivered_ratio_this_present = ActivePacerRatio(false, 0.0, output[0] + 1u);
    return;
  }
  selector_owner = context;
  const double minimum = allow_sub2 ? 1.0 : 2.0;
  const double controller_desired =
      (queue_pacer.Draining() && queue_pacer.HeldRatio() > 0.0)
          ? std::min(desired, queue_pacer.HeldRatio())
          : desired;
  const double budgeted = budget.Limit(controller_desired);
  const double normal_goal = DfgClampHonored(dfg_clamp_engaged, stats.stock_count)
      ? budgeted
      : proven_pacing.Limit(render_recovery.Limit(budgeted, target), target);
  const double goal_with_start = (installed.load(std::memory_order_acquire) && sub2::Available())
      ? normal_goal
      : startup_pair.Limit(normal_goal, target, now, stats.reflex_driven,
                           last_throughput.real_fps, last_throughput.work_ms, last_throughput.wait_ms);
  const double goal = sub2_probe.Limit(goal_with_start);
  const double ceiling = retained ? 2. : static_cast<double>(maximum + 1);
  double raw_bounded = std::clamp(goal, 1.0, ceiling);
  if (cur_snap >= 2u && uncapped_ratio_snap > 0.05 && uncapped_ratio_snap < static_cast<double>(cur_snap) - 0.05) {
    const double snap_floor = (cur_snap >= 3u) ? 2.0 : 1.0;
    raw_bounded = std::min(raw_bounded, std::clamp(uncapped_ratio_snap, snap_floor, ceiling));
  }
  const double previous_ratio = ratio;
  double bounded = sub2_probe.Active() ? raw_bounded
                                       : SnapIntegerBoundary(raw_bounded, previous_ratio, minimum, ceiling);
  bool vrr_follower_snapped = false;
  if (eligible_vrr_follower) {
    // Scale raw_bounded from display refresh (144) to vrr_target_out (138.24) unless already using uncapped_ratio_snap.
    double vrr_input_ratio = raw_bounded;
    if (!monitor_indirect && target > 1.0 && vrr_target_out > 1.0 && !(cur_snap >= 2u && uncapped_ratio_snap > 0.05 && raw_bounded <= uncapped_ratio_snap + 1e-4)) {
      vrr_input_ratio = raw_bounded * (vrr_target_out / static_cast<double>(target));
    }
    const double vrr_ratio = vrr_follower.Select(true, vrr_input_ratio, 1.0, ceiling, now);
    if (std::abs(vrr_ratio - 1.0) < 1e-6) {
      // Clean native 1x above ~92.6 real FPS: disable FG cleanly with zero overhead.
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
  if (non_vrr_active && last_work_period_ms > 0.0 && (!helper_fixed_refresh || monitor_indirect || queue_pacer.Draining()) && last_work_period_ms * 1.04 < pace_period_ms) {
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
  if (!vrr_follower_snapped && (ratio < 2.0 || (retained && ratio == 2.0))) {
    const bool real_only = slots == 1;
    const float phase = real_only ? .5f : aligned_phase(0, 2);
    bool repeated = false;
    if (!sub2::Schedule(context, real_only, phase, repeated)) {
      ratio = previous_ratio;
      delivered_ratio_this_present = ActivePacerRatio(false, 0.0, output[0] + 1u);
      return;
    }
    if (repeated) ratio = previous_ratio;
    else slot_error = end - slots;
    resume_sub2_target = stats.target;
    if (!repeated) {
      ++stats.sub2_plans;
      stats.sub2_real_only += real_only;
    }
    if (stock_skipped) ++stats.recovered_skips;
    output[0] = output[1] = 1;
    output[2] = 1 + (static_cast<uint8_t>(output[7]) == 0 ? 1u : 0u);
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
    const auto id = sub2::FrameId(context);
    keyed_phases[id % keyed_phases.size()] = {context, id, pair, 1};
  } else {
    pending[(head + queued++) % pending.size()] = pair;
  }
  if (stock_skipped) ++stats.recovered_skips;
  output[0] = pair.count;
  output[1] = pair.count;
  output[2] = pair.count + (static_cast<uint8_t>(output[7]) == 0 ? 1u : 0u);
  delivered_ratio_this_present = ActivePacerRatio(true, ratio, slots);
}

template <size_t provider>
uint32_t OnCompute(void* data, uint8_t multiple) {
  const auto result = compute_original[provider](data, multiple);
  if (result != 1 || !data) return result;
  auto* input = static_cast<uint8_t*>(data);
  uint32_t index, count;
  float stock;
  std::memcpy(&index, input + 0x52c, sizeof(index));
  std::memcpy(&count, input + 0x530, sizeof(count));
  std::memcpy(&stock, input + 0x534, sizeof(stock));
  if (count < 1 || count > 5 || index < 1 || index > count) return result;
  saw_supported_compute.store(true, std::memory_order_release);
  float sub2_phase = stock;
  if (sub2::ConsumePhase(index, count, stock, sub2_phase)) {
    std::memcpy(input + 0x534, &sub2_phase, sizeof(sub2_phase));
    return result;
  }
  std::lock_guard guard(lock);
  if (!armed) return result;
  FramePhases* keyed = nullptr;
  if (sub2::Available()) {
    void* owner = nullptr;
    uint64_t id = 0;
    if (!sub2::WorkerIdentity(owner, id)) return result;
    auto& frame = keyed_phases[id % keyed_phases.size()];
    if (frame.owner != owner || frame.id != id) return result;
    keyed = &frame;
  } else if (!queued) {
    return result;
  }
  auto& next = keyed ? keyed->next : next_index;
  if (next == 1 && index != 1) return result;
  Pair& pair = keyed ? keyed->pair : pending[head];
  if (count != pair.count || index != next ||
      !std::isfinite(stock) || std::abs(stock - static_cast<float>(index) / static_cast<float>(count + 1)) > 0.00001f) {
    stats.expected_count = pair.count;
    ++stats.phase_mismatches;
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
    if (keyed) keyed->owner = nullptr;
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

HMODULE FindCachedModule(const wchar_t* filename, const wchar_t* family) {
  if (!GetModuleHandleW(filename)) return nullptr;
  HMODULE modules[1024]{};
  DWORD bytes = 0;
  if (!K32EnumProcessModules(GetCurrentProcess(), modules, sizeof(modules), &bytes)) return nullptr;
  for (size_t i = 0; i < std::min(std::size(modules), bytes / sizeof(HMODULE)); ++i) {
    wchar_t path[2048]{};
    const auto length = GetModuleFileNameW(modules[i], path, static_cast<DWORD>(std::size(path)));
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
    if (MatchesHash(module, provider.sha256)) {
      image = &provider;
      break;
    }
  auto* address = image ? reinterpret_cast<uint8_t*>(module) + image->offset : nullptr;
  auto* callback = index == 0 ? OnCompute<0> : OnCompute<1>;
  if (address && !std::memcmp(address, compute_entry, sizeof(compute_entry)) &&
      hooks.Add(index == 0 ? "Bundled DLSS-G phase" : "Cached DLSS-G phase", address,
                reinterpret_cast<void*>(callback), reinterpret_cast<void**>(&compute_original[index]), log)) {
    provider_modules[index] = module;
    if (plugin_module && (image == &providers[0] || image == &providers[1])) {
      if (sub2::Install(index, plugin_module, module, log)) {
        verified_provider_ready.store(true, std::memory_order_release);
        if (log)
          log(index == 0 ? "Dynamic Fractional: sub-2x history and submission hooks ready (bundled)."
                         : "Dynamic Fractional: sub-2x history and submission hooks ready (cached).");
      } else if (log) {
        log("Dynamic Fractional: sub-2x hook group unavailable. Regular Dynamic FG remains available.");
      }
    }
  } else {
    FreeLibrary(module);
    if (log) log("DLSS-G provider did not match a supported phase callback");
  }
}

void UpdateProviders(void (*log)(const char*)) {
  if (!installed.load(std::memory_order_acquire) || refused.load(std::memory_order_acquire)) return;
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
  HMODULE sl = FindCachedModule(L"1B0_E658703.dll", L"\\sl_dlss_g_0\\versions\\");
  const bool cached = sl != nullptr;
  if (!sl) {
    if (bundled_plugin_rejected.load(std::memory_order_acquire)) return;
    if (!GetModuleHandleExW(0, plugin.name, &sl)) return;
  }
  auto* selector = reinterpret_cast<uint8_t*>(sl) + plugin.offset;
  if (log) native_log = log;
  if (!MatchesHash(sl, plugin.sha256) ||
      std::memcmp(selector, select_entry, sizeof(select_entry))) {
    FreeLibrary(sl);
    if (!cached) {
      bundled_plugin_rejected.store(true, std::memory_order_release);
      if (log) log("Dynamic Fractional: bundled sl.dlss_g.dll is not the verified build; waiting for driver-cached plugin.");
    } else {
      refused.store(true, std::memory_order_release);
      if (log) log("Dynamic Fractional: unsupported or modified cached DLL; using stock NVIDIA Dynamic.");
    }
    return;
  }
  if (!hooks.Add("Streamline fractional selector", selector, reinterpret_cast<void*>(OnSelect),
                 reinterpret_cast<void**>(&select_original), log)) {
    hooks.RemoveAll(log);
    FreeLibrary(sl);
    refused.store(true, std::memory_order_release);
    if (log) log("Dynamic Fractional: unsupported or modified DLL; using stock NVIDIA Dynamic.");
    return;
  }
  plugin_module = sl;
  installed.store(true, std::memory_order_release);
  if (log) {
    log(cached ? "Dynamic Fractional: pinned NVIDIA selector installed on driver-cached Streamline FG plugin."
               : "Dynamic Fractional: pinned NVIDIA selector installed on bundled Streamline FG plugin.");
  }
  UpdateProviders(log);
}

}  // namespace

bool RecheckInferredCapOnIncrease(uint32_t previous, uint32_t requested) {
  std::lock_guard guard(lock);
  if (!confirmed_driver_cap.RaiseDensity(previous, requested)) return false;
  retained_cap.Reset();
  refresh_cap_restored = false;
  driver_pacing.Reset();
  stats.driver_cap = 0;
  dfg_probe.Reset();
  SetDfgClampState(false, DfgClampProbeTracker::Decision::probing, 0, 0);
  return true;
}

void PublishDynamicInteger(uint64_t real_count, uint64_t generated_count, float base, bool dynamic) {
  std::lock_guard guard(lock);
  const auto integer = dynamic && armed && stats.vendor_dynamic
      ? ExactSubmittedInteger(real_count, generated_count, stats.requested_ratio) : 0u;
  const auto tenths = base > 0 && base < 6553.f ? static_cast<uint64_t>(std::lround(base * 10)) : 0;
  const auto verified = integer && tenths && integer == last_dynamic_integer;
  last_dynamic_integer = integer;
  const uint64_t sync_tick = sync_integer_tick.load(std::memory_order_relaxed);
  const bool sync_fresh = sync_tick != 0 && (GetTickCount64() - sync_tick) < 1500;
  if (verified) {
    integer_meter.Publish(L"Local\\NativeFractionalDLSSG.Verified.v3.%lu",
                          (GetTickCount64() << 32) | (tenths << 16) | (integer * 100u));
  } else if (!sync_fresh) {
    integer_meter.Publish(L"Local\\NativeFractionalDLSSG.Verified.v3.%lu", 0);
  }
}

void PublishApexOverlay(uint32_t mult, float base_fps, bool dynamic) {
  std::lock_guard guard(lock);
  if (mult < 2u || !std::isfinite(base_fps) || base_fps <= 0.f) {
    PublishFractionalMeter(0, 0.f);
    PublishSyncIntegerMeter(0, 0.f);
    return;
  }
  const uint32_t clamped = std::min(mult, 6u);
  const uint32_t hundredths = clamped * 100u;
  PublishSyncIntegerMeter(hundredths, base_fps);
  if (dynamic) {
    PublishFractionalMeter(hundredths, base_fps);
  } else {
    PublishFractionalMeter(0, 0.f);
  }
}

void NoteVerifiedFullPair(float target, float real_rate, float submitted) {
  std::lock_guard guard(lock);
  if (stats.reflex_driven) driver_pacing.NoteVerifiedFullPair(target, real_rate, submitted);
}

uint32_t EffectiveTarget(uint32_t requested) {
  std::lock_guard guard(lock);
  uint32_t out = LimitToOutput(requested);
  if constexpr (helper_fixed_refresh) {
    if (!current_monitor_indirect.load(std::memory_order_relaxed)) {
      const double r = static_cast<double>(current_monitor_refresh_mhz.load(std::memory_order_relaxed)) / 1000.0;
      const double ref = (r >= 48.0) ? r : (stats.refresh >= 48.0 ? stats.refresh : static_cast<double>(requested));
      if (ref >= 48.0) {
        const uint32_t vrr_safe = static_cast<uint32_t>(std::floor(ref - (ref * ref) / 3600.0));
        if (vrr_safe >= 48u) out = std::min(out, vrr_safe);
      }
    }
  }
  return out;
}

void SetStartupReference(uint32_t target, double base, double now_ms) {
  std::lock_guard guard(lock);
  startup_pair.Begin(target, base, now_ms);
}

void Configure(uint32_t target, bool vendor_dynamic, bool reset, bool density_only) {
  std::lock_guard guard(lock);
  if (vendor_dynamic && stats.vendor_dynamic && confirmed_driver_cap.RaiseDensity(stats.target, target)) {
    retained_cap.Reset();
    refresh_cap_restored = false;
    driver_pacing.Reset();
    stats.driver_cap = 0;
    dfg_probe.Reset();
    SetDfgClampState(false, DfgClampProbeTracker::Decision::probing, 0, 0);
  }
  if (reset || target != stats.target || !vendor_dynamic) startup_pair.Reset();
  if (density_only && stats.vendor_dynamic && vendor_dynamic) {
    if (stats.target != target) {
      sub2_activation.TargetChanged(target < stats.target);
      stats.target = target;
      stats.measured = false;
      stats.pacing_target = 0;
      sub2_probe.Reset();
      sub2::EndMeasurement();
      ClearBudgetWindow();
      InvalidateMeter();
    }
    return;
  }
  if (!target) {
    sub2_activation.Reset();
    cap_refresh = 0;
    confirmed_driver_cap.Reset();
    refresh_cap_restored = false;
    driver_pacing.Reset();
    dfg_probe.Reset();
    SetDfgClampState(false, DfgClampProbeTracker::Decision::probing, 0, 0);
  }
  if (reset || target != stats.target || vendor_dynamic != stats.vendor_dynamic) {
    const bool configuration_changed = target != stats.target || vendor_dynamic != stats.vendor_dynamic;
    if (target && target != resume_sub2_target) resume_sub2_target = 0;
    if (reset || !vendor_dynamic || !stats.vendor_dynamic) sub2_activation.Reset();
    else if (target != stats.target) sub2_activation.TargetChanged(target < stats.target);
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
      native_output = 0;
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
  bool refresh_providers = false;
  {
    std::lock_guard guard(lock);
    now = now_ms;
    delivered_ratio_this_present = 1.0;
    const bool hooks_installed = installed.load(std::memory_order_acquire);
    armed = usable && stats.vendor_dynamic && stats.target && hooks_installed;
    if (!armed) {
      ClearPairs();
      cadence.Reset();
      recent_cadence.Reset();
      sub2_activation.Reset();
      SetDfgClampState(false, DfgClampProbeTracker::Decision::probing, 0, 0);
    }
    if (usable && stats.vendor_dynamic && !hooks_installed && !refused.load(std::memory_order_acquire) && now >= next_check) {
      next_check = now + 1000;
      try_install = true;
    } else if (hooks_installed && !verified_provider_ready.load(std::memory_order_acquire) && now >= next_check) {
      next_check = now + 500;
      refresh_providers = true;
    }
  }
  if (try_install) {
    TryInstall(log);
    std::lock_guard guard(lock);
    armed = usable && stats.vendor_dynamic && stats.target && installed.load(std::memory_order_acquire);
  } else if (refresh_providers) {
    UpdateProviders(log);
  }
}

void AfterPresent(double now_ms, unsigned submitted, bool valid, double sync_ms, double source_ms) {
  std::lock_guard guard(lock);
  if (!stats.target || !stats.vendor_dynamic) return;
  // The helper presents asynchronously from the game. Its presentation
  // timestamp measures delivery, while only the source timestamp measures
  // the cadence that should drive generation.
  static bool last_from_source = false;
  const bool from_source = source_ms > 0.0;
  const double frame_ms = from_source ? source_ms : now_ms;
  const double gap = last_real > 0 && last_from_source == from_source ? frame_ms - last_real : 0.0;
  last_real = frame_ms;
  last_from_source = from_source;
  if (gap > 0 && gap < 125) {
    if (!armed || (!valid && !from_source)) {
      cadence.Reset();
      recent_cadence.Reset();
    } else {
      cadence.Observe(gap);
      recent_cadence.Observe(gap);
      sub2_activation.Observe(gap, sync_ms);
    }
    smooth_ms = smooth_ms > 0 ? 0.95 * smooth_ms + 0.05 * std::clamp(gap, 0.6 * smooth_ms, 1.4 * smooth_ms) : gap;
    if (gap_count < gaps.size()) gaps[gap_count++] = static_cast<float>(gap);
  } else if (gap >= 125) {
    ClearPairs();
    cadence.Reset();
    recent_cadence.Reset();
    sub2_activation.Reset();
    resume_at = now_ms + 150;
    smooth_ms = 0;
  }
  if (SampleSub2(now_ms, gap, submitted, valid, sync_ms)) return;
  SampleBudget(now_ms, gap, submitted, valid, sync_ms);
  stats.active = armed && last_phase > 0 && now_ms - last_phase < 1100;
  if (window_start == 0) {
    window_start = now_ms;
    ClearMeterWindow();
    return;
  }
  ++real;
  if (valid && submitted >= 1 && submitted <= 6) {
    native_output += submitted;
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
    stats.reconstructed_fps = 0;
    stats.native_generated_fps = stats.generated_fps;
    stats.completion_meter = false;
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
  native_output = 0;
  window_start = now_ms;
  window_valid = true;
}

void Stop(bool exiting, void (*log)(const char*)) {
  Configure(0, false, true);
  sub2::Stop(exiting, log);
  if (exiting) return;
  hooks.RemoveAll(log);
  for (HMODULE& mod : provider_modules) {
    if (mod) {
      FreeLibrary(mod);
      mod = nullptr;
    }
  }
  if (plugin_module) {
    FreeLibrary(plugin_module);
    plugin_module = nullptr;
  }
  installed.store(false, std::memory_order_release);
  refused.store(false, std::memory_order_release);
  bundled_plugin_rejected.store(false, std::memory_order_release);
  rejected_bundled_provider = nullptr;
  saw_supported_compute.store(false, std::memory_order_release);
  verified_provider_ready.store(false, std::memory_order_release);
  std::lock_guard guard(lock);
  ratio_meter.Close();
  rate_meter.Close();
  integer_meter.Close();
  last_dynamic_integer = 0;
  sync_integer_tick.store(0, std::memory_order_relaxed);
  driver_pacing.Reset();
  retained_cap.Reset();
  refresh_cap_restored = false;
  dfg_probe.Reset();
  ResetQueuePacerLocked();
  current_monitor = 0;
  render_recovery = {};
  proven_pacing.Reset();
}

Stats Read() {
  std::lock_guard guard(lock);
  Stats view = stats;
  const auto ann = sub2::ReadAnnounceTelemetry();
  view.dfg_clamp_active = dfg_clamp_engaged;
  view.queue_pacer_us = queue_pacer_limit.load(std::memory_order_relaxed);
  view.queue_ms = static_cast<float>(last_present_queue_ms);
  view.present_ms = static_cast<float>(last_present_call_ms);
  view.gpu_exec_ms = static_cast<float>(last_gpu_exec_ms);
  view.work_ms = static_cast<float>(last_work_period_ms);
  view.reflex_sleep_ms = static_cast<float>(smooth_reflex_sleep_ms);
  view.monitor_indirect = current_monitor_indirect.load(std::memory_order_relaxed);
  view.monitor_refresh_hz = static_cast<float>(current_monitor_refresh_mhz.load(std::memory_order_relaxed)) / 1000.f;
  view.fg_off_sleeps = fg_off_sleep_count.load(std::memory_order_relaxed);
  view.clamp_clamped = ann.clamped;
  view.clamp_total = ann.total;
  view.clamp_orig_max = ann.last_orig_max;
  view.clamp_sent_max = ann.last_sent_max;
  view.clamp_slots = ann.last_slots;
  view.clamp_target = ann.last_target;
  view.sub2_probe_active = last_sub2_probe_diag;
  view.desired_ratio = static_cast<float>(last_desired_diag);
  return view;
}

DisplayContext UpdateDisplayContext(void* window, void* monitor_ptr, bool focused, double now_ms, void (*log)(const char*)) {
  if (log && !native_log) native_log = log;
  DisplayContext out{};
  out.focused = focused;
  current_foreground.store(focused, std::memory_order_relaxed);

  HMONITOR monitor = static_cast<HMONITOR>(monitor_ptr);
  if (!monitor && window) monitor = MonitorFromWindow(static_cast<HWND>(window), MONITOR_DEFAULTTONULL);
  const uintptr_t monitor_key = reinterpret_cast<uintptr_t>(monitor);

  static HMONITOR last_queried_monitor = nullptr;
  static double last_query_ms = -10000.0;
  static MonitorDisplayInfo cached_info{};
  static double last_logged_refresh_hz = 0.0;

  if (monitor && (monitor != last_queried_monitor || now_ms - last_query_ms >= 5000.0)) {
    const auto dinfo = QueryMonitorDisplayInfo(monitor);
    const uint32_t mhz = (dinfo.refresh_hz >= 20.0 && dinfo.refresh_hz <= 1000.0)
        ? static_cast<uint32_t>(std::lround(dinfo.refresh_hz * 1000.0))
        : 0u;
    const bool prev_indirect = current_monitor_indirect.exchange(dinfo.indirect, std::memory_order_relaxed);
    current_monitor_refresh_mhz.store(mhz, std::memory_order_relaxed);
    if (monitor != last_queried_monitor || prev_indirect != dinfo.indirect ||
        std::abs(dinfo.refresh_hz - last_logged_refresh_hz) > 0.5) {
      out.changed = (last_queried_monitor != nullptr);
      if (log) {
        char dmsg[160];
        std::snprintf(dmsg, sizeof(dmsg),
                      "Display context: monitor 0x%llx, indirect %d, refresh %.2f Hz.",
                      static_cast<unsigned long long>(monitor_key),
                      dinfo.indirect ? 1 : 0, dinfo.refresh_hz);
        log(dmsg);
      }
      last_logged_refresh_hz = dinfo.refresh_hz;
    }
    cached_info = dinfo;
    last_queried_monitor = monitor;
    last_query_ms = now_ms;
  }

  out.indirect = cached_info.indirect;
  out.refresh_hz = cached_info.refresh_hz;

  std::lock_guard guard(lock);
  if (monitor_key) current_monitor = monitor_key;
  if (previous_foreground && !focused) {
    out.focus_lost = true;
    smooth_ms = last_real = 0;
    cadence.Reset();
    recent_cadence.Reset();
    sub2_activation.Reset();
    ClearBudgetWindow();
    dfg_probe.Reset();
    ResetQueuePacerLocked();
    SetDfgClampState(false, DfgClampProbeTracker::Decision::probing, 0, 0);
  }
  previous_foreground = focused;
  return out;
}

void EnsureProviders(void (*log)(const char*)) {
  if (log && !native_log) native_log = log;
  if (!installed.load(std::memory_order_acquire) && !refused.load(std::memory_order_acquire)) {
    TryInstall(log);
  } else {
    UpdateProviders(log);
  }
}

bool DfgClampHooksReady() {
  return installed.load(std::memory_order_acquire) && sub2::Available();
}

void NotifyReflexConfig(uint32_t mode, uint32_t limit_us, bool known) {
  std::lock_guard guard(lock);
  if (known != game_reflex_known || mode != game_reflex_mode || limit_us != game_reflex_limit_us) {
    game_reflex_mode = mode;
    game_reflex_limit_us = limit_us;
    game_reflex_known = known;
    ++reflex_config_epoch;
  }
}

ReflexDecision ResolveBringReflex(uint32_t requested_mode, uint32_t requested_cap_fps, bool fg_active, uint32_t legacy_cadence_us) {
  const bool indirect = current_monitor_indirect.load(std::memory_order_relaxed);
  const double refresh_hz = static_cast<double>(current_monitor_refresh_mhz.load(std::memory_order_relaxed)) / 1000.0;
  uint32_t cap = requested_cap_fps;
  uint32_t game_limit = 0;
  uint32_t pacer_us = 0;
  bool non_vrr = false;
  bool hooks_ready = false;
  {
    std::lock_guard guard(lock);
    hooks_ready = installed.load(std::memory_order_acquire) && sub2::Available();
    if (requested_cap_fps) {
      game_limit = indirect ? CeilRefreshPeriodUs(static_cast<double>(requested_cap_fps))
                            : (1000000u / requested_cap_fps);
      if (fg_active) {
        const auto limit = confirmed_driver_cap.Value() ? confirmed_driver_cap.Value()
                                                        : static_cast<uint32_t>(std::lround(cap_refresh));
        cap = limit ? std::min(requested_cap_fps, limit) : requested_cap_fps;
      } else {
        cap = requested_cap_fps;
      }
    } else {
      game_limit = 0;
      cap = 0;
    }
    non_vrr = fg_active && non_vrr_clamp_active.load(std::memory_order_relaxed);
    pacer_us = fg_active ? queue_pacer_limit.load(std::memory_order_relaxed) : 0u;
    const uint32_t snap_n = fg_active ? snapped_integer_mult.load(std::memory_order_relaxed) : 0u;
    const bool vrr_follow = fg_active && vrr_follower_active.load(std::memory_order_relaxed);
    if (vrr_follow) {
      non_vrr = false;
      pacer_us = 0u;
    }
    if (snap_n >= 2u && refresh_hz >= 48.0) {
      const double base_vrr_ceiling = refresh_hz - (refresh_hz * refresh_hz) / 3600.0;
      const double safe_ceiling = (!vrr_follow && (non_vrr || indirect))
          ? refresh_hz
          : base_vrr_ceiling;
      const double target_out = std::min(safe_ceiling, cap ? static_cast<double>(cap) : refresh_hz);
      if (target_out > 1.0) {
        const uint32_t snap_us = static_cast<uint32_t>(std::ceil(1000000.0 * static_cast<double>(snap_n) / target_out));
        bool apply_snap = true;
        if constexpr (helper_fixed_refresh) {
          const double cur_real = static_cast<double>(stats.real_fps);
          if (vrr_follow && cur_real > 10.0 && cur_real < (target_out / static_cast<double>(snap_n)) - 2.0) {
            apply_snap = false;
          }
        }
        if (apply_snap) {
          pacer_us = std::max(pacer_us, snap_us);
        }
      }
    }
    const uint32_t effective_cadence_us = fg_active ? legacy_cadence_us : 0u;
    const auto resolved = ResolveReflexOptions(indirect, refresh_hz, requested_mode, game_limit, cap,
                                               effective_cadence_us, pacer_us, non_vrr || !hooks_ready);
    if (hooks_ready && fg_active && confirmed_driver_cap.Value() && cap && game_reflex_known &&
        requested_mode != 0 && resolved.frame_limit_us == (indirect ? CeilRefreshPeriodUs(cap) : (1000000u / cap))) {
      inferred_reflex_cap_applied = (cap < requested_cap_fps);
    } else {
      inferred_reflex_cap_applied = false;
    }
    ReflexDecision out{};
    out.mode = resolved.mode;
    out.frame_limit_us = resolved.frame_limit_us;
    out.queue_pacer_active = (pacer_us != 0u);
    out.indirect_override = resolved.indirect_override;
    out.indirect_sleep_needed = !fg_active && indirect && (resolved.mode != 0u);
    return out;
  }
}

bool UpdateQueuePacer(const ReflexPacerSample& sample, double sleep_ms, void (*log)(const char*)) {
  if (log && !native_log) native_log = log;
  if (sample.valid_frames == 0) {
    const std::lock_guard guard(lock);
    smooth_reflex_sleep_ms = smooth_reflex_sleep_ms > 0.0
        ? (0.8 * smooth_reflex_sleep_ms + 0.2 * sleep_ms)
        : sleep_ms;
    return false;
  }
  if (!non_vrr_clamp_active.load(std::memory_order_relaxed)) {
    const std::lock_guard guard(lock);
    smooth_reflex_sleep_ms = smooth_reflex_sleep_ms > 0.0
        ? (0.8 * smooth_reflex_sleep_ms + 0.2 * sleep_ms)
        : sleep_ms;
    const double count_d = static_cast<double>(sample.valid_frames);
    const double avg_gpu_exec_ms = sample.gpu_exec_count
        ? (static_cast<double>(sample.gpu_exec_sum_us) / static_cast<double>(sample.gpu_exec_count)) / 1000.0
        : -1.0;
    const double avg_cpu_work_ms = (static_cast<double>(sample.cpu_work_sum_us) / count_d) / 1000.0;
    last_gpu_exec_ms = avg_gpu_exec_ms;
    if (avg_gpu_exec_ms > 0.0) last_work_period_ms = std::max(avg_gpu_exec_ms, avg_cpu_work_ms);
    else if (avg_cpu_work_ms > 0.0) last_work_period_ms = avg_cpu_work_ms;
    return false;
  }
  const std::lock_guard guard(lock);
  smooth_reflex_sleep_ms = smooth_reflex_sleep_ms > 0.0
      ? (0.8 * smooth_reflex_sleep_ms + 0.2 * sleep_ms)
      : sleep_ms;
  const double count_d = static_cast<double>(sample.valid_frames);
  const double avg_queue_us = static_cast<double>(sample.queue_sum_us) / count_d;
  const double avg_present_us = static_cast<double>(sample.present_sum_us) / count_d;
  const double avg_gpu_exec_ms = sample.gpu_exec_count
      ? (static_cast<double>(sample.gpu_exec_sum_us) / static_cast<double>(sample.gpu_exec_count)) / 1000.0
      : -1.0;
  const double avg_cpu_work_ms = (static_cast<double>(sample.cpu_work_sum_us) / count_d) / 1000.0;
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
  const uint32_t prev_limit = queue_pacer_limit.load(std::memory_order_relaxed);
  const auto out = queue_pacer.Observe(
      non_vrr_clamp_active.load(std::memory_order_relaxed),
      stats.refresh, delivered_ratio_this_present, avg_queue_us);
  uint32_t limit_us = out.limit_us;
  if constexpr (helper_fixed_refresh) {
    if (!current_monitor_indirect.load(std::memory_order_relaxed)) {
      // On physical displays in the out-of-process helper, bypass the unbounded
      // FixedRefreshQueuePacer (which can trap FPS at 36/27 after stalls) and use
      // a short, bounded queue drain when flip-queue backlog exceeds 6 ms OR
      // when an extra overlapped GPU frame stays stuck (gpu_exec > base_ms + 2.5 ms).
      const double base_ms = recent_cadence.Ready() ? recent_cadence.Period() : smooth_ms;
      const bool valid_base = (base_ms > 2.0 && base_ms < 25.0);
      const bool queue_high = (avg_queue_us > 6000.0);
      const bool gpu_overlap_high = (valid_base && avg_gpu_exec_ms > 0.0 && avg_gpu_exec_ms > base_ms + 5.0);
      const bool queue_low = (avg_queue_us <= 3500.0);
      const bool gpu_overlap_low = (!valid_base || avg_gpu_exec_ms <= 0.0 || avg_gpu_exec_ms <= base_ms + 2.5);
      limit_us = 0u;
      if (helper_drain_polls > 0u) {
        if ((queue_low && gpu_overlap_low) || helper_drain_polls >= 8u) {
          if (log) {
            char dmsg[160];
            std::snprintf(dmsg, sizeof(dmsg),
                          "HelperQueueDrain: finished (queue %.1f ms, gpu %.1f ms, polls %u).",
                          last_present_queue_ms, avg_gpu_exec_ms, helper_drain_polls);
            log(dmsg);
          }
          helper_drain_polls = 0u;
          helper_drain_high = 0u;
          helper_drain_limit_us = 0u;
          helper_drain_cooldown = 30u;
        } else {
          ++helper_drain_polls;
          limit_us = helper_drain_limit_us;
        }
      } else if (helper_drain_cooldown > 0u) {
        --helper_drain_cooldown;
      } else if (queue_high || gpu_overlap_high) {
        const uint32_t needed = queue_high ? 2u : 3u;
        if (++helper_drain_high >= needed) {
          if (valid_base) {
            helper_drain_limit_us = static_cast<uint32_t>(std::lround(base_ms * 1000.0)) + 2500u;
            helper_drain_polls = 1u;
            limit_us = helper_drain_limit_us;
            if (log) {
              char dmsg[180];
              std::snprintf(dmsg, sizeof(dmsg),
                            "HelperQueueDrain: started (queue %.1f ms, gpu %.1f ms, base %.2f ms, limit %u us).",
                            last_present_queue_ms, avg_gpu_exec_ms, base_ms, limit_us);
              log(dmsg);
            }
          }
          helper_drain_high = 0u;
        }
      } else {
        helper_drain_high = 0u;
      }
    }
  }
  queue_pacer_limit.store(limit_us, std::memory_order_relaxed);
  if (out.released_now) recent_cadence.Reset();
  if (log) {
    char pmsg[192];
    if (out.engaged_now) {
      std::snprintf(pmsg, sizeof(pmsg),
                    "FixedRefreshPacer: engaged (queue %.1f ms, present %.1f ms, held %.2fx, limit %u us).",
                    last_present_queue_ms, last_present_call_ms, out.held_ratio, limit_us);
      log(pmsg);
    } else if (out.released_now) {
      std::snprintf(pmsg, sizeof(pmsg),
                    "FixedRefreshPacer: released (queue %.1f ms, present %.1f ms, limit %u us).",
                    last_present_queue_ms, last_present_call_ms, limit_us);
      log(pmsg);
    }
  }
  return limit_us != prev_limit;
}

uint32_t QueuePacerPollStride() {
  const std::lock_guard guard(lock);
  const uint32_t ceil_base_us = CeilRefreshPeriodUs(stats.refresh);
  const bool fast_release = delivered_ratio_this_present <= 1.01 && ceil_base_us > 0 &&
      queue_pacer_limit.load(std::memory_order_relaxed) > ceil_base_us + 200u;
  return (queue_pacer.Draining() || fast_release) ? 1u : 2u;
}

void NoteIndirectFallbackSleep(void (*log)(const char*)) {
  if (fg_off_sleep_count.fetch_add(1, std::memory_order_relaxed) == 0 && log) {
    log("Indirect display: FG-OFF Reflex sleep active.");
  }
}

uint64_t CalculatePresentQueueUs(uint64_t sim_end, uint64_t submit_start, uint64_t submit_end,
                                 uint64_t present_start, uint64_t present_end) {
  return ComputePresentQueueUs(sim_end, submit_start, submit_end, present_start, present_end);
}

bool ShouldIndirectDisplaySleep(bool indirect, bool foreground, bool indirect_reflex,
                                uint32_t requested_mode, uint64_t now_tick_ms,
                                uint64_t last_native_sleep_tick_ms) {
  return ShouldRunIndirectFallbackSleep(indirect, foreground, indirect_reflex,
                                        requested_mode, now_tick_ms, last_native_sleep_tick_ms);
}

DisplayContext QueryMonitorInfo(void* monitor) {
  DisplayContext out{};
  const auto info = QueryMonitorDisplayInfo(static_cast<HMONITOR>(monitor));
  out.indirect = info.indirect;
  out.refresh_hz = info.refresh_hz;
  return out;
}

bool NonVrrActive() {
  return non_vrr_clamp_active.load(std::memory_order_relaxed) &&
         !vrr_follower_active.load(std::memory_order_relaxed);
}

}  // namespace hsf::fractional
