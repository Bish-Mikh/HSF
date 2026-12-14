#include "fractional_fg.h"
#include "hook_patch.h"
#include "generation_budget.h"

#include <windows.h>
#include <bcrypt.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <cwchar>
#include <iterator>
#include <mutex>
#include <string>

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
Compute compute_original = nullptr;
HMODULE provider_module = nullptr, plugin_module = nullptr;
std::array<Pair, 8> pending{};
size_t head = 0, queued = 0;
uint32_t next_index = 1;
void* selector_owner = nullptr;
Stats stats;
bool installed = false, refused = false, armed = false;
double next_check = 0, now = 0, resume_at = 0, last_real = 0, smooth_ms = 0;
double slot_error = 0, ratio = 0, window_start = 0, last_phase = 0;
double last_measurement = 0;
uint32_t real = 0, generated = 0;
RenderCadence cadence;
DriverPacingInterval driver_pacing;
bool window_valid = true;
std::array<uint32_t, 7> completed_counts{}, reported_counts{};
uint32_t changed_groups = 0;
HANDLE meter_mapping = nullptr;
volatile LONG64* meter_view = nullptr;
GenerationBudget budget;
RenderPacingRecovery render_recovery;
ThroughputSample last_throughput;
double budget_start = 0, budget_time = 0, budget_work = 0, budget_wait = 0, budget_ratios = 0;
uint32_t budget_real = 0, budget_output = 0;

void ClearBudgetWindow() {
  budget_start = budget_time = budget_work = budget_wait = budget_ratios = 0;
  budget_real = budget_output = 0;
}

void SampleBudget(double now_ms, double gap, unsigned submitted, bool valid, double sync_ms) {
  if (!armed || ratio < 2 || !valid || submitted < 1 || submitted > 6 || gap <= 0 || gap >= 125) {
    ClearBudgetWindow();
    return;
  }
  if (budget_real == 0) budget_start = now_ms - gap;
  const double wait = std::clamp(sync_ms, 0.0, gap);
  budget_time += gap;
  budget_wait += wait;
  budget_work += gap - wait;
  budget_ratios += ratio;
  ++budget_real;
  budget_output += submitted;
  if (now_ms - budget_start < 350 || budget_real < 6) return;
  last_throughput = {budget_ratios / budget_real, 1000 * budget_real / budget_time,
                    1000 * budget_output / budget_time, budget_work / budget_real,
                    budget_wait / budget_real};
  budget.Observe(last_throughput, stats.pacing_target);
  render_recovery.Observe(last_throughput, stats.pacing_target, stats.reflex_driven);
  stats.budget_ceiling = static_cast<float>(budget.Ceiling());
  if (!stats.render_recovery && render_recovery.Active()) ++stats.recovery_trials;
  stats.render_recovery = render_recovery.Active();
  ClearBudgetWindow();
}
std::array<float, 256> gaps{};
size_t gap_count = 0;

void PublishFractionalMeter(uint32_t hundredths) {
  // One aligned word lets the external reader sample the timestamp and ratio together.
  if (hundredths && !meter_view) {
    wchar_t name[64];
    std::swprintf(name, std::size(name), L"Local\\NativeFractionalDLSSG.Verified.v1.%lu", GetCurrentProcessId());
    meter_mapping = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, sizeof(LONG64), name);
    if (!meter_mapping) return;
    meter_view = static_cast<volatile LONG64*>(MapViewOfFile(meter_mapping, FILE_MAP_WRITE, 0, 0, sizeof(LONG64)));
    if (!meter_view) {
      CloseHandle(meter_mapping);
      meter_mapping = nullptr;
      return;
    }
  }
  if (meter_view) {
    const auto sample = hundredths ? (GetTickCount64() << 16) | hundredths : 0;
    InterlockedExchange64(meter_view, static_cast<LONG64>(sample));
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
}

uint32_t VerifiedHundredths() {
  if (!stats.active || !window_valid || !real || changed_groups < 2) return 0;
  uint32_t matched_sizes = 0, extra_completed = 0, extra_reported = 0;
  for (size_t size = 1; size < completed_counts.size(); ++size) {
    const uint32_t matched = std::min(completed_counts[size], reported_counts[size]);
    if (matched) ++matched_sizes;
    extra_completed += completed_counts[size] - matched;
    extra_reported += reported_counts[size] - matched;
  }
  // A worker may complete one group across a measurement boundary.
  if (matched_sizes < 2 || extra_completed > 1 || extra_reported > 1) return 0;
  const auto hundredths = 100 + (100 * generated + real / 2) / real;
  return hundredths % 100 ? hundredths : 0;
}

void ClearPairs() {
  InvalidateMeter();
  head = queued = 0;
  next_index = 1;
  selector_owner = nullptr;
  slot_error = ratio = last_phase = 0;
  stats.active = false;
}

void Reject() {
  ++stats.rejected;
  ClearPairs();
  cadence.Reset();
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
  select_original(context, output);
  std::lock_guard guard(lock);
  if (!armed || now < resume_at || smooth_ms <= 0 || !output) return;
  // Fields of the pinned Streamline selector's argument block. Keep the
  // vendor's Reflex ownership, limiter settings and timing fields intact.
  float vendor_target = 0, refresh = 0;
  uint64_t native_period_us = 0;
  std::memcpy(&vendor_target, output + 12, sizeof(vendor_target));
  std::memcpy(&native_period_us, output + 14, sizeof(native_period_us));
  std::memcpy(&refresh, output + 18, sizeof(refresh));
  const auto maximum = std::min(output[17], 5u);
  stats.reflex_driven = static_cast<uint8_t>(output[20]) != 0;
  const auto native_slots = std::min(output[0], maximum) + 1;
  const double last_period = last_throughput.work_ms + last_throughput.wait_ms;
  const bool paced_group = cadence.Stable() && last_period > 0 && last_throughput.wait_ms >= .60 * last_period &&
                           std::abs(native_period_us / 1000.0 - cadence.Period()) < .30;
  stats.driver_cap = static_cast<float>(driver_pacing.Observe(refresh, static_cast<double>(native_period_us),
                                                             stats.reflex_driven, paced_group ? native_slots : 0));
  const double stock_target = PacingTarget(stats.target, vendor_target, refresh);
  const auto target = static_cast<float>(stats.driver_cap > 0 ? std::min<double>(stock_target, stats.driver_cap) : stock_target);
  if (std::abs(target - stats.pacing_target) > .5f) {
    budget.Reset();
    ClearBudgetWindow();
    stats.budget_ceiling = 0;
  }
  stats.pacing_target = target;
  stats.refresh = refresh;
  stats.native_period_ms = static_cast<float>(native_period_us) / 1000.f;
  stats.stock_count = output[0];
  if (target <= 0 || maximum == 0) return;

  // Observe the actual cadence of real frames. This includes game-side
  // pacing, which the driver's estimation interval need not include.
  const bool steady = cadence.Stable();
  double desired = target * (steady ? cadence.Period() : smooth_ms) / 1000.0;
  const double whole = std::round(desired);
  if (steady && std::abs(whole - desired) <= .035) desired = whole;
  const bool stock_skipped = output[0] == 0;
  if (stock_skipped) {
    ++stats.native_skips;
    // Reflex can choose 1x on isolated frames of a steady, externally
    // locked game. Honor that choice until the real cadence is established.
    if (!steady || desired < 1.92) return;
  }
  if ((selector_owner && selector_owner != context) || queued == pending.size()) {
    Reject();
    return;
  }
  selector_owner = context;
  const double bounded = std::clamp(render_recovery.Limit(budget.Limit(desired), target), 2.0,
                                    static_cast<double>(maximum + 1));
  stats.requested_ratio = static_cast<float>(bounded);
  ratio = ratio == 0 ? bounded : std::clamp(ratio + std::clamp(bounded - ratio, -0.025, 0.025),
                                             2.0, static_cast<double>(maximum + 1));
  const double end = slot_error + ratio;
  const auto slots = static_cast<uint32_t>(std::floor(end + 0.5));
  Pair pair;
  pair.count = slots - 1;
  for (uint32_t i = 0; i < pair.count; ++i)
    pair.phases[i] = static_cast<float>((i + 1 - slot_error) / ratio);
  slot_error = end - slots;
  pending[(head + queued++) % pending.size()] = pair;
  if (stock_skipped) ++stats.recovered_skips;
  output[0] = pair.count;
  output[1] = pair.count;
  output[2] = pair.count + (static_cast<uint8_t>(output[7]) == 0 ? 1u : 0u);
}

uint32_t OnCompute(void* data, uint8_t multiple) {
  const auto result = compute_original(data, multiple);
  if (result != 1 || !data) return result;
  auto* input = static_cast<uint8_t*>(data);
  uint32_t index, count;
  float stock;
  std::memcpy(&index, input + 0x52c, sizeof(index));
  std::memcpy(&count, input + 0x530, sizeof(count));
  std::memcpy(&stock, input + 0x534, sizeof(stock));
  if (count < 1 || count > 5 || index < 1 || index > count) return result;
  std::lock_guard guard(lock);
  if (!armed || !queued) return result;
  // The vendor queue can finish a group already in flight before the first planned group.
  if (next_index == 1 && index != 1) return result;
  Pair& pair = pending[head];
  if (count != pair.count || index != next_index ||
      !std::isfinite(stock) || std::abs(stock - static_cast<float>(index) / static_cast<float>(count + 1)) > 0.00001f) {
    stats.expected_count = pair.count;
    stats.expected_index = next_index;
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
    head = (head + 1) % pending.size();
    --queued;
    next_index = 1;
  } else {
    ++next_index;
  }
  ++stats.phases;
  last_phase = now;
  return result;
}

void TryInstall(void (*log)(const char*)) {
  HMODULE sl = nullptr, ngx = nullptr;
  if (!GetModuleHandleExW(0, plugin.name, &sl)) return;
  const Image* image = nullptr;
  for (const auto& provider : providers) {
    if (GetModuleHandleExW(0, provider.name, &ngx)) {
      image = &provider;
      break;
    }
  }
  if (!image) {
    FreeLibrary(sl);
    return;
  }
  auto* selector = reinterpret_cast<uint8_t*>(sl) + plugin.offset;
  auto* compute = reinterpret_cast<uint8_t*>(ngx) + image->offset;
  if (!MatchesHash(sl, plugin.sha256) || !MatchesHash(ngx, image->sha256) ||
      std::memcmp(selector, select_entry, sizeof(select_entry)) ||
      std::memcmp(compute, compute_entry, sizeof(compute_entry)) ||
      !hooks.Add("DLSS-G fractional phase", compute, reinterpret_cast<void*>(OnCompute), reinterpret_cast<void**>(&compute_original), log) ||
      !hooks.Add("Streamline fractional selector", selector, reinterpret_cast<void*>(OnSelect), reinterpret_cast<void**>(&select_original), log)) {
    hooks.RemoveAll(log);
    FreeLibrary(ngx);
    FreeLibrary(sl);
    refused = true;
    log("Dynamic Fractional: unsupported or modified DLL; using stock NVIDIA Dynamic.");
    return;
  }
  provider_module = ngx;
  plugin_module = sl;
  installed = true;
  log("Dynamic Fractional: pinned NVIDIA selector and phase callbacks installed.");
}

}  // namespace

void Configure(uint32_t target, bool vendor_dynamic, bool reset) {
  std::lock_guard guard(lock);
  if (reset || target != stats.target || vendor_dynamic != stats.vendor_dynamic) {
    const bool configuration_changed = target != stats.target || vendor_dynamic != stats.vendor_dynamic;
    ClearPairs();
    ClearBudgetWindow();
    cadence.Reset();
    last_throughput = {};
    if (configuration_changed) {
      budget.Reset();
      render_recovery.StopTrial();
      stats.render_recovery = false;
      stats.budget_ceiling = 0;
      stats.pacing_target = stats.refresh = stats.native_period_ms = stats.requested_ratio = stats.driver_cap = 0;
      stats.reflex_driven = false;
    }
    armed = false;
    resume_at = now + (configuration_changed ? 150.0 : std::clamp(smooth_ms, 16.0, 50.0));
    if (!target || !vendor_dynamic) {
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
  if (!stats.target) return;
  const double gap = last_real > 0 ? now_ms - last_real : 0;
  last_real = now_ms;
  if (gap > 0 && gap < 125) {
    if (!armed || !valid || submitted < 1 || submitted > 6) cadence.Reset();
    else cadence.Observe(gap);
    smooth_ms = smooth_ms > 0 ? 0.95 * smooth_ms + 0.05 * std::clamp(gap, 0.6 * smooth_ms, 1.4 * smooth_ms) : gap;
    if (gap_count < gaps.size()) gaps[gap_count++] = static_cast<float>(gap);
  } else if (gap >= 125) {
    ClearPairs();
    cadence.Reset();
    resume_at = now_ms + 150;
    smooth_ms = 0;
  }
  SampleBudget(now_ms, gap, submitted, valid, sync_ms);
  stats.active = armed && last_phase > 0 && now_ms - last_phase < 500;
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
  PublishFractionalMeter(VerifiedHundredths());
  ClearMeterWindow();
  stats.real_fps = static_cast<float>(1000 * real / elapsed);
  if (window_valid && real > 0) {
    stats.generated_fps = static_cast<float>(1000 * generated / elapsed);
    stats.submitted_fps = stats.real_fps + stats.generated_fps;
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
  Configure(0, false, true);
  if (exiting) return;
  hooks.RemoveAll(log);
  if (provider_module) FreeLibrary(provider_module);
  if (plugin_module) FreeLibrary(plugin_module);
  provider_module = plugin_module = nullptr;
  installed = false;
  std::lock_guard guard(lock);
  if (meter_view) {
    UnmapViewOfFile(const_cast<LONG64*>(meter_view));
    CloseHandle(meter_mapping);
    meter_view = nullptr;
    meter_mapping = nullptr;
  }
  driver_pacing.Reset();
  render_recovery = {};
}

Stats Read() {
  std::lock_guard guard(lock);
  return stats;
}

}  // namespace hsf::fractional
