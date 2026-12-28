#include "apex_reflex.h"

#include "hsf_log.h"

#include <windows.h>
#include <evntrace.h>
#include <TraceLoggingProvider.h>

#include <algorithm>
#include <atomic>
#include <cstring>
#include <mutex>
#include <random>
#include <thread>

// Official NVIDIA PCLStats TraceLogging ETW provider (0D216F06-82A6-4D49-BC4F-8F38AE56EFAB).
// Consumed by PresentMon, RTSS, FrameView, and NVIDIA Overlay to compute PC Latency (PCL).
TRACELOGGING_DEFINE_PROVIDER(
    g_pcl_stats_provider,
    "PCLStatsTraceLoggingProvider",
    (0x0D216F06, 0x82A6, 0x4D49, 0xBC, 0x4F, 0x8F, 0x38, 0xAE, 0x56, 0xEF, 0xAB));

namespace hsf::apex_reflex {
namespace {

constexpr const char* LOG = "APEX_REFLEX";

// Public NVIDIA NVAPI interface IDs (nvapi_interface.h).
constexpr uint32_t kNvApiInitialize = 0x0150E828u;
constexpr uint32_t kNvApiD3dSetSleepMode = 0xAC1CA9E0u;
constexpr uint32_t kNvApiD3dSleep = 0x852CD1D2u;
constexpr uint32_t kNvApiD3dSetLatencyMarker = 0xD9984C05u;
constexpr uint32_t kNvApiD3dGetLatency = 0x1A587F9Cu;

constexpr int kNvApiOk = 0;

uint64_t NowQpc() {
  LARGE_INTEGER c{};
  QueryPerformanceCounter(&c);
  return static_cast<uint64_t>(c.QuadPart);
}

template <typename T>
constexpr uint32_t MakeNvApiVersion(uint32_t ver) {
  return static_cast<uint32_t>(sizeof(T)) | (ver << 16);
}

#pragma pack(push, 8)
struct NvSetSleepModeParamsV1 {
  uint32_t version;
  uint8_t bLowLatencyMode;
  uint8_t bLowLatencyBoost;
  uint32_t minimumIntervalUs;
  uint8_t bUseMarkersToOptimize;
  uint8_t bUseMinQueueTime;
  uint8_t rsvd[30];
};
static_assert(sizeof(NvSetSleepModeParamsV1) == 44, "NV_SET_SLEEP_MODE_PARAMS_V1 must be 44 bytes");

struct NvLatencyMarkerParamsV1 {
  uint32_t version;
  uint64_t frameID;
  uint32_t markerType;
  uint8_t rsvd[64];
};

struct NvLatencyFrameReport {
  uint64_t frameID;
  uint64_t inputSampleTime;
  uint64_t simStartTime;
  uint64_t simEndTime;
  uint64_t renderSubmitStartTime;
  uint64_t renderSubmitEndTime;
  uint64_t presentStartTime;
  uint64_t presentEndTime;
  uint64_t driverStartTime;
  uint64_t driverEndTime;
  uint64_t osRenderQueueStartTime;
  uint64_t osRenderQueueEndTime;
  uint64_t gpuRenderStartTime;
  uint64_t gpuRenderEndTime;
  uint32_t gpuActiveRenderTimeUs;
  uint32_t gpuFrameTimeUs;
  uint8_t rsvd[120];
};

struct NvLatencyResultParamsV1 {
  uint32_t version;
  NvLatencyFrameReport frameReport[64];
  uint8_t rsvd[32];
};
#pragma pack(pop)

using QueryInterfaceFn = void*(__cdecl*)(uint32_t);
using InitializeFn = int(__cdecl*)();
using SetSleepModeFn = int(__cdecl*)(IUnknown*, NvSetSleepModeParamsV1*);
using SleepFn = int(__cdecl*)(IUnknown*);
using SetLatencyMarkerFn = int(__cdecl*)(IUnknown*, NvLatencyMarkerParamsV1*);
using GetLatencyFn = int(__cdecl*)(IUnknown*, NvLatencyResultParamsV1*);

std::mutex g_mutex;
HMODULE g_nvapi_dll = nullptr;
ID3D12Device* g_device = nullptr;
InitializeFn g_init_fn = nullptr;
SetSleepModeFn g_set_sleep_mode = nullptr;
SleepFn g_sleep = nullptr;
SetLatencyMarkerFn g_set_marker = nullptr;
GetLatencyFn g_get_latency = nullptr;

std::atomic<bool> g_ready{false};
std::atomic<uint64_t> g_frame_id{1};
bool g_etw_registered = false;

// PCLStats ping state (mirrors NVIDIA Reflex SDK pclstats.h).
std::atomic<UINT> g_pcl_ping_msg{0};
std::atomic<bool> g_pcl_ping_pending{false};
std::atomic<uint64_t> g_last_ping_post_qpc{0};
std::atomic<uint64_t> g_last_sim_start_qpc{0};
HHOOK g_pcl_hook = nullptr;
HWND g_pcl_hwnd = nullptr;
DWORD g_pcl_thread_id = 0;
HANDLE g_pcl_stop_event = nullptr;
std::thread g_pcl_ping_thread;
bool g_pcl_first_ping_logged = false;

bool g_applied_valid = false;
bool g_applied_ll = false;
bool g_applied_boost = false;
uint32_t g_applied_interval_us = 0;

ULONGLONG g_last_poll_ms = 0;
uint64_t g_last_report_frame = 0;
bool g_get_latency_failed = false;

LRESULT CALLBACK ObservePclPingMessage(int code, WPARAM action, LPARAM data) {
  const UINT ping = g_pcl_ping_msg.load(std::memory_order_relaxed);
  if (code >= 0 && action == PM_REMOVE && data && ping &&
      reinterpret_cast<const MSG*>(data)->message == ping) {
    g_pcl_ping_pending.store(true, std::memory_order_release);
  }
  return CallNextHookEx(nullptr, code, action, data);
}

void StopPclPingLocked() {
  if (g_pcl_stop_event) SetEvent(g_pcl_stop_event);
  if (g_pcl_ping_thread.joinable()) g_pcl_ping_thread.join();
  if (g_pcl_stop_event) {
    CloseHandle(g_pcl_stop_event);
    g_pcl_stop_event = nullptr;
  }
  if (g_pcl_hook) {
    UnhookWindowsHookEx(g_pcl_hook);
    g_pcl_hook = nullptr;
  }
  g_pcl_ping_msg.store(0, std::memory_order_relaxed);
  g_pcl_ping_pending.store(false, std::memory_order_relaxed);
  g_last_ping_post_qpc.store(0, std::memory_order_relaxed);
  g_pcl_hwnd = nullptr;
  g_pcl_thread_id = 0;
  g_pcl_first_ping_logged = false;
}

void PclPingLoop(HWND hwnd, DWORD thread_id, UINT msg, HANDLE stop_event) {
  std::mt19937 rng(static_cast<uint32_t>(GetTickCount64() ^ GetCurrentThreadId()));
  std::uniform_int_distribution<DWORD> dist(100, 300);
  while (WaitForSingleObject(stop_event, dist(rng)) == WAIT_TIMEOUT) {
    if (!IsWindow(hwnd)) continue;
    // Do not pile up another ping while the previous ping is still waiting to be tagged.
    if (g_pcl_ping_pending.load(std::memory_order_acquire)) continue;
    g_last_ping_post_qpc.store(NowQpc(), std::memory_order_release);
    if (g_etw_registered) {
      TraceLoggingWrite(g_pcl_stats_provider, "PCLStatsInput",
                        TraceLoggingUInt32(thread_id, "IdThread"));
    }
    PostMessageW(hwnd, msg, 0, 0);
  }
}

void EmitPingMarker(uint64_t frame_id) {
  const bool ok = Mark(Marker::PcLatencyPing, frame_id);
  if (!g_pcl_first_ping_logged) {
    g_pcl_first_ping_logged = true;
    hsflog::Writef(LOG, "PCLStats: first input ping tagged on frame %llu (ok=%d)",
                   static_cast<unsigned long long>(frame_id), ok ? 1 : 0);
  }
}

}  // namespace

bool Init(ID3D12Device* device) {
  if (!device) return false;
  std::lock_guard<std::mutex> lock(g_mutex);
  if (g_ready.load(std::memory_order_acquire) && g_device == device) return true;

  if (!g_nvapi_dll) {
    g_nvapi_dll = LoadLibraryW(L"nvapi64.dll");
    if (!g_nvapi_dll) {
      hsflog::Write(LOG, "nvapi64.dll not available; direct Reflex/PCL disabled");
      return false;
    }
    const auto query = reinterpret_cast<QueryInterfaceFn>(GetProcAddress(g_nvapi_dll, "nvapi_QueryInterface"));
    if (!query) {
      hsflog::Write(LOG, "nvapi_QueryInterface missing");
      return false;
    }
    g_init_fn = reinterpret_cast<InitializeFn>(query(kNvApiInitialize));
    g_set_sleep_mode = reinterpret_cast<SetSleepModeFn>(query(kNvApiD3dSetSleepMode));
    g_sleep = reinterpret_cast<SleepFn>(query(kNvApiD3dSleep));
    g_set_marker = reinterpret_cast<SetLatencyMarkerFn>(query(kNvApiD3dSetLatencyMarker));
    g_get_latency = reinterpret_cast<GetLatencyFn>(query(kNvApiD3dGetLatency));
    if (!g_init_fn || !g_set_sleep_mode || !g_sleep || !g_set_marker) {
      hsflog::Write(LOG, "required NVAPI Reflex entry points missing");
      return false;
    }
    const int init_rc = g_init_fn();
    if (init_rc != kNvApiOk) {
      hsflog::Writef(LOG, "NvAPI_Initialize returned %d", init_rc);
      return false;
    }
  }

  if (!g_etw_registered) {
    if (SUCCEEDED(TraceLoggingRegister(g_pcl_stats_provider))) {
      g_etw_registered = true;
      TraceLoggingWrite(g_pcl_stats_provider, "PCLStatsInit");
    }
  }

  g_device = device;
  g_applied_valid = false;
  g_last_poll_ms = 0;
  g_last_report_frame = 0;
  g_get_latency_failed = false;
  g_ready.store(true, std::memory_order_release);
  hsflog::Writef(LOG, "direct NVAPI Reflex + PCLStats ETW ready on D3D12 device %p (GetLatency=%d, ETW=%d)",
                 static_cast<void*>(device), g_get_latency ? 1 : 0, g_etw_registered ? 1 : 0);
  return true;
}

bool Ready() { return g_ready.load(std::memory_order_acquire); }

void StartPclPing(HWND hwnd) {
  if (!hwnd || !IsWindow(hwnd)) return;
  DWORD pid = 0;
  const DWORD thread_id = GetWindowThreadProcessId(hwnd, &pid);
  if (!thread_id || pid != GetCurrentProcessId()) return;

  std::lock_guard<std::mutex> lock(g_mutex);
  if (g_pcl_hwnd == hwnd && g_pcl_hook != nullptr) return;
  StopPclPingLocked();

  const UINT msg = RegisterWindowMessageW(L"PC_Latency_Stats_Ping");
  if (msg == 0) {
    hsflog::Writef(LOG, "PCLStats: RegisterWindowMessageW failed (%lu)", GetLastError());
    return;
  }
  g_pcl_ping_msg.store(msg, std::memory_order_relaxed);
  g_pcl_hook = SetWindowsHookExW(WH_GETMESSAGE, ObservePclPingMessage, nullptr, thread_id);
  if (!g_pcl_hook) {
    g_pcl_ping_msg.store(0, std::memory_order_relaxed);
    hsflog::Writef(LOG, "PCLStats: WH_GETMESSAGE hook failed on thread %lu (%lu)", thread_id, GetLastError());
    return;
  }
  g_pcl_stop_event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
  if (!g_pcl_stop_event) {
    StopPclPingLocked();
    return;
  }
  g_pcl_hwnd = hwnd;
  g_pcl_thread_id = thread_id;
  g_pcl_ping_thread = std::thread(PclPingLoop, hwnd, thread_id, msg, g_pcl_stop_event);
  hsflog::Writef(LOG, "PCLStats: active ping + ETW on HWND %p (thread %lu, msg 0x%x)",
                 static_cast<void*>(hwnd), thread_id, msg);
}

void FlushPendingPclPingForCurrentFrame(uint64_t frame_id) {
  if (!g_pcl_ping_pending.load(std::memory_order_acquire)) return;
  const uint64_t ping_qpc = g_last_ping_post_qpc.load(std::memory_order_acquire);
  const uint64_t sim_qpc = g_last_sim_start_qpc.load(std::memory_order_acquire);
  // Only tag current frame N if the ping arrived BEFORE SimulationStart(N) so I2FS = sim_start - ping >= 0.
  if (ping_qpc == 0 || sim_qpc == 0 || ping_qpc > sim_qpc) return;
  if (g_pcl_ping_pending.exchange(false, std::memory_order_acq_rel)) {
    EmitPingMarker(frame_id);
  }
}

void FlushPendingPclPing(uint64_t frame_id) {
  if (!g_pcl_ping_pending.exchange(false, std::memory_order_acq_rel)) return;
  EmitPingMarker(frame_id);
}

bool Configure(bool low_latency, bool boost, uint32_t base_fps_cap) {
  if (!Ready()) return false;
  const uint32_t interval_us = base_fps_cap > 0 ? (1000000u / base_fps_cap) : 0u;
  std::lock_guard<std::mutex> lock(g_mutex);
  if (!g_device || !g_set_sleep_mode) return false;
  if (g_applied_valid && g_applied_ll == low_latency && g_applied_boost == boost && g_applied_interval_us == interval_us) {
    return true;
  }
  NvSetSleepModeParamsV1 params{};
  params.version = MakeNvApiVersion<NvSetSleepModeParamsV1>(1);
  params.bLowLatencyMode = low_latency ? 1 : 0;
  params.bLowLatencyBoost = (low_latency && boost) ? 1 : 0;
  params.minimumIntervalUs = interval_us;
  params.bUseMarkersToOptimize = 1;
  params.bUseMinQueueTime = 0;
  const int rc = g_set_sleep_mode(g_device, &params);
  if (rc == kNvApiOk) {
    g_applied_valid = true;
    g_applied_ll = low_latency;
    g_applied_boost = boost;
    g_applied_interval_us = interval_us;
    hsflog::Writef(LOG, "NvAPI_D3D_SetSleepMode: LL=%d Boost=%d baseCap=%u (%u us) -> OK",
                   low_latency ? 1 : 0, boost ? 1 : 0, base_fps_cap, interval_us);
    return true;
  }
  static int err_logged = 0;
  if (err_logged++ < 5) {
    hsflog::Writef(LOG, "NvAPI_D3D_SetSleepMode failed: %d (sizeof=%zu)", rc, sizeof(NvSetSleepModeParamsV1));
  }
  return false;
}

bool Sleep() {
  if (!Ready() || !g_sleep || !g_device) return false;
  return g_sleep(g_device) == kNvApiOk;
}

bool Mark(Marker marker, uint64_t frame_id) {
  if (!Ready() || !g_set_marker || !g_device) return false;
  if (marker == Marker::SimulationStart) {
    g_last_sim_start_qpc.store(NowQpc(), std::memory_order_release);
  }
  if (g_etw_registered) {
    TraceLoggingWrite(g_pcl_stats_provider, "PCLStatsEvent",
                      TraceLoggingUInt32(static_cast<uint32_t>(marker), "Marker"),
                      TraceLoggingUInt64(frame_id, "FrameID"));
  }
  NvLatencyMarkerParamsV1 params{};
  params.version = MakeNvApiVersion<NvLatencyMarkerParamsV1>(1);
  params.frameID = frame_id;
  params.markerType = static_cast<uint32_t>(marker);
  const int rc = g_set_marker(g_device, &params);
  if (rc != kNvApiOk) {
    static int mark_err = 0;
    if (mark_err++ < 3) {
      hsflog::Writef(LOG, "NvAPI_D3D_SetLatencyMarker(%u) failed: %d (sizeof=%zu)",
                     static_cast<unsigned>(marker), rc, sizeof(NvLatencyMarkerParamsV1));
    }
    return false;
  }
  return true;
}

bool PollLatencyMs(float& out_pipeline_ms, float* out_work_ms, LatencyBreakdown* out_breakdown) {
  if (!Ready() || !g_get_latency || !g_device || g_get_latency_failed) return false;
  const ULONGLONG now = GetTickCount64();
  if (now - g_last_poll_ms < 400) return false;
  g_last_poll_ms = now;

  NvLatencyResultParamsV1 res{};
  res.version = MakeNvApiVersion<NvLatencyResultParamsV1>(1);
  const int rc = g_get_latency(g_device, &res);
  if (rc != kNvApiOk) {
    static int lat_err = 0;
    if (lat_err++ < 3) {
      hsflog::Writef(LOG, "NvAPI_D3D_GetLatency failed: %d (sizeof=%zu)", rc, sizeof(NvLatencyResultParamsV1));
    }
    if (rc == -9) g_get_latency_failed = true;  // NVAPI_INCOMPATIBLE_STRUCT_VERSION
    return false;
  }

  uint64_t pipe_samples[64];
  uint64_t work_samples[64];
  uint64_t sim_samples[64];
  uint64_t gpu_samples[64];
  uint64_t pres_samples[64];
  uint64_t queue_samples[64];
  uint32_t count = 0;
  uint32_t work_count = 0;
  uint32_t sim_count = 0, gpu_count = 0, pres_count = 0, queue_count = 0;
  uint64_t newest = g_last_report_frame;
  const uint64_t current = g_frame_id.load(std::memory_order_relaxed);
  for (const auto& r : res.frameReport) {
    if (r.frameID == 0 || r.frameID <= g_last_report_frame || r.frameID > current) continue;
    if (r.simStartTime == 0) continue;
    const uint64_t end_t = (r.gpuRenderEndTime >= r.presentEndTime && r.gpuRenderEndTime > r.simStartTime)
                               ? r.gpuRenderEndTime
                               : r.presentEndTime;
    if (end_t <= r.simStartTime) continue;
    const uint64_t dt = end_t - r.simStartTime;
    if (dt > 1000000ULL) continue;
    if (count < 64) pipe_samples[count++] = dt;
    const uint64_t cpu_us = (r.simEndTime > r.simStartTime && (r.simEndTime - r.simStartTime) < 200000ULL)
                                ? (r.simEndTime - r.simStartTime) : 0ULL;
    const uint64_t gpu_us = (r.gpuActiveRenderTimeUs > 0 && r.gpuActiveRenderTimeUs < 200000u)
                                ? static_cast<uint64_t>(r.gpuActiveRenderTimeUs)
                                : ((r.gpuRenderEndTime > r.gpuRenderStartTime && (r.gpuRenderEndTime - r.gpuRenderStartTime) < 200000ULL)
                                       ? (r.gpuRenderEndTime - r.gpuRenderStartTime) : 0ULL);
    if (cpu_us > 0 && sim_count < 64) sim_samples[sim_count++] = cpu_us;
    if (gpu_us > 0 && gpu_count < 64) gpu_samples[gpu_count++] = gpu_us;
    if (r.presentStartTime > 0 && r.presentEndTime > r.presentStartTime && (r.presentEndTime - r.presentStartTime) < 200000ULL && pres_count < 64) {
      pres_samples[pres_count++] = r.presentEndTime - r.presentStartTime;
    }
    if (r.simEndTime > 0 && r.presentStartTime > r.simEndTime && (r.presentStartTime - r.simEndTime) < 500000ULL && queue_count < 64) {
      queue_samples[queue_count++] = r.presentStartTime - r.simEndTime;
    }
    const uint64_t w_us = (gpu_us > cpu_us) ? gpu_us : cpu_us;
    if (w_us >= 500ULL && work_count < 64) {
      work_samples[work_count++] = w_us;
    }
    if (r.frameID > newest) newest = r.frameID;
  }
  g_last_report_frame = newest;
  if (count == 0) return false;
  std::sort(pipe_samples, pipe_samples + count);
  out_pipeline_ms = static_cast<float>(pipe_samples[count / 2]) / 1000.0f;
  if (out_work_ms && work_count > 0) {
    std::sort(work_samples, work_samples + work_count);
    *out_work_ms = static_cast<float>(work_samples[work_count / 2]) / 1000.0f;
  }
  if (out_breakdown) {
    out_breakdown->pipe_ms = out_pipeline_ms;
    out_breakdown->frames = count;
    if (sim_count > 0) { std::sort(sim_samples, sim_samples + sim_count); out_breakdown->sim_ms = static_cast<float>(sim_samples[sim_count / 2]) / 1000.0f; }
    if (gpu_count > 0) { std::sort(gpu_samples, gpu_samples + gpu_count); out_breakdown->gpu_ms = static_cast<float>(gpu_samples[gpu_count / 2]) / 1000.0f; }
    if (pres_count > 0) { std::sort(pres_samples, pres_samples + pres_count); out_breakdown->pres_ms = static_cast<float>(pres_samples[pres_count / 2]) / 1000.0f; }
    if (queue_count > 0) { std::sort(queue_samples, queue_samples + queue_count); out_breakdown->queue_ms = static_cast<float>(queue_samples[queue_count / 2]) / 1000.0f; }
  }
  return true;
}

void DiscardPendingReports() {
  g_last_report_frame = g_frame_id.load(std::memory_order_relaxed);
  g_last_poll_ms = GetTickCount64();
}

uint64_t NextFrameId() { return g_frame_id.fetch_add(1, std::memory_order_relaxed) + 1; }
uint64_t CurrentFrameId() { return g_frame_id.load(std::memory_order_relaxed); }

void Shutdown() {
  std::lock_guard<std::mutex> lock(g_mutex);
  StopPclPingLocked();
  if (g_ready.exchange(false, std::memory_order_acq_rel) && g_device && g_set_sleep_mode) {
    NvSetSleepModeParamsV1 params{};
    params.version = MakeNvApiVersion<NvSetSleepModeParamsV1>(1);
    params.bLowLatencyMode = 0;
    params.bLowLatencyBoost = 0;
    params.minimumIntervalUs = 0;
    params.bUseMarkersToOptimize = 0;
    g_set_sleep_mode(g_device, &params);
  }
  if (g_etw_registered) {
    TraceLoggingWrite(g_pcl_stats_provider, "PCLStatsShutdown");
    TraceLoggingUnregister(g_pcl_stats_provider);
    g_etw_registered = false;
  }
  g_device = nullptr;
  g_applied_valid = false;
}

}  // namespace hsf::apex_reflex
