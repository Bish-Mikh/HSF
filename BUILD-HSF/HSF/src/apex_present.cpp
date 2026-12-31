#include "apex_present.h"

#include "apex_fg.h"
#include "apex_reflex.h"
#include "reflex2/reflex2.h"
#include "hsf_log.h"

namespace hsf::sub2 {
void RegisterPresentIdentity();
void UnregisterPresentIdentity();
bool CapturePresentIdentity();
void MarkRealPresent(uint64_t start, uint64_t end);
}

#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <thread>

namespace hsf::apex_present {
namespace {

using Microsoft::WRL::ComPtr;
constexpr const char* LOG = "APEX";

using PresentFn = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, UINT);
using GetBufferFn = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, REFIID, void**);
using SetFullscreenStateFn = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, BOOL, IDXGIOutput*);
using ResizeBuffersFn = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, UINT, UINT, DXGI_FORMAT, UINT);
using Present1Fn = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain1*, UINT, UINT, const DXGI_PRESENT_PARAMETERS*);
using GetCurrentBackBufferIndexFn = UINT(STDMETHODCALLTYPE*)(IDXGISwapChain3*);
using ResizeBuffers1Fn = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain3*, UINT, UINT, UINT, DXGI_FORMAT, UINT, const UINT*, IUnknown* const*);

constexpr int SLOT_PRESENT = 8;
constexpr int SLOT_GET_BUFFER = 9;
constexpr int SLOT_SET_FULLSCREEN = 10;
constexpr int SLOT_RESIZE_BUFFERS = 13;
constexpr int SLOT_PRESENT1 = 22;
constexpr int SLOT_GET_CURRENT_INDEX = 36;
constexpr int SLOT_RESIZE_BUFFERS1 = 39;

double NowMs() {
  static const double freq = [] {
    LARGE_INTEGER f{};
    QueryPerformanceFrequency(&f);
    return f.QuadPart > 0 ? 1000.0 / static_cast<double>(f.QuadPart) : 0.0;
  }();
  LARGE_INTEGER c{};
  QueryPerformanceCounter(&c);
  return static_cast<double>(c.QuadPart) * freq;
}

bool WriteSlot(void** table, int index, void* fn) {
  DWORD old = 0;
  if (!VirtualProtect(table + index, sizeof(void*), PAGE_READWRITE, &old)) return false;
  table[index] = fn;
  DWORD unused = 0;
  VirtualProtect(table + index, sizeof(void*), old, &unused);
  return true;
}

void Barrier(ID3D12GraphicsCommandList* list, ID3D12Resource* resource, D3D12_RESOURCE_STATES from, D3D12_RESOURCE_STATES to) {
  if (from == to) return;
  D3D12_RESOURCE_BARRIER b{};
  b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
  b.Transition = {resource, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, from, to};
  list->ResourceBarrier(1, &b);
}

struct Table {
  void** table = nullptr;
  PresentFn present = nullptr;
  GetBufferFn get_buffer = nullptr;
  SetFullscreenStateFn set_fullscreen = nullptr;
  ResizeBuffersFn resize = nullptr;
  Present1Fn present1 = nullptr;
  GetCurrentBackBufferIndexFn get_current_index = nullptr;
  ResizeBuffers1Fn resize1 = nullptr;
};

struct Packet {
  hsf::apex::Session* session = nullptr;
  uint32_t ring_slot = 0;
  uint32_t gen_count = 0;
  double period_ms = 16.667;
  bool allow_tearing = false;
  uint64_t frame_id = 0;
  uint64_t eval_fence_value = 0;
};

Table g_table{};
std::atomic<IDXGISwapChain*> g_swap{nullptr};
std::atomic<bool> g_active{false};
std::atomic<bool> g_shut{false};
std::atomic<DXGI_FORMAT> g_format{DXGI_FORMAT_UNKNOWN};
std::atomic<bool> g_reflex_sleep_on{true};
std::atomic<float> g_reflex_pipeline_ms{-1.f};
std::atomic<float> g_smoothed_base_fps{60.f};
std::atomic<float> g_smoothed_uncapped_fps{60.f};
double g_last_reflex_sleep_ms = 0.0;
double g_last_wait_prev_ms = 0.0;
std::atomic<float> g_last_pacer_eval_wait_ms{0.f};
double g_last_pcl_diag_ms = 0.0;
hsf::apex_reflex::LatencyBreakdown g_last_breakdown{};
double g_smoothed_work_ms = 16.667;
bool g_has_driver_work = false;
std::atomic<uint32_t> g_base_cap_fps{0};
double g_pace_anchor_ms = 0.0;
HANDLE g_game_pace_timer = nullptr;
std::atomic<uint32_t> g_reset_gen{0};
std::atomic<double> g_warmup_until_ms{0.0};
std::atomic<UINT> g_game_index{0};
thread_local bool t_in_real_present = false;

ShownCallback g_shown_cb = nullptr;
MeterCallback g_meter_cb = nullptr;
PrePresentCallback g_pre_present_cb = nullptr;

// Protected by g_proxy_mutex.
std::mutex g_proxy_mutex;
ComPtr<ID3D12Device> g_device;
ComPtr<ID3D12CommandQueue> g_queue;         // Dedicated HIGH-priority present queue (owns swap chain)
ComPtr<ID3D12CommandQueue> g_render_queue;  // Game's render queue (for cross-queue passthrough sync)
ComPtr<ID3D12Fence> g_pass_sync_fence;
UINT64 g_pass_sync_value = 0;
std::array<ComPtr<ID3D12Resource>, DXGI_MAX_SWAP_CHAIN_BUFFERS> g_proxy;
UINT g_proxy_count = 0;
UINT g_width = 0;
UINT g_height = 0;
bool g_allow_tearing = false;
std::atomic<bool> g_fullscreen{false};

// Passthrough copy resources (used only when Apex is OFF or on reset/1x frames).
struct PassSlot {
  ComPtr<ID3D12CommandAllocator> allocator;
  UINT64 busy_until = 0;
};
std::array<PassSlot, 4> g_pass_slots;
ComPtr<ID3D12GraphicsCommandList> g_pass_list;
ComPtr<ID3D12Fence> g_pass_fence;
HANDLE g_pass_event = nullptr;
UINT64 g_pass_fence_value = 0;
size_t g_pass_slot_idx = 0;

// Pending generated frame handoff from FeedFrame() -> HookPresent() on the game thread.
struct PendingFrame {
  hsf::apex::Session* session = nullptr;
  uint32_t ring_slot = 0;
  uint32_t gen_count = 0;
  bool valid = false;
  uint64_t eval_fence_value = 0;
};
PendingFrame g_pending{};
double g_last_game_present_ms = 0.0;
double g_smoothed_period_ms = 16.667;

// Pacer thread state.
std::mutex g_pacer_mutex;
std::condition_variable g_pacer_cv;
std::condition_variable g_pacer_idle_cv;
std::thread g_pacer_thread;
bool g_pacer_running = false;
bool g_pacer_stop = false;
bool g_pacer_busy = false;
std::deque<Packet> g_packet_queue;
std::atomic<bool> g_flush_current{false};
std::atomic<bool> g_abort_current{false};
HANDLE g_wake_event = nullptr;

bool EnsurePassthroughLocked() {
  if (g_pass_list) return true;
  if (!g_device) return false;
  HRESULT hr = S_OK;
  for (auto& s : g_pass_slots) {
    if (SUCCEEDED(hr)) hr = g_device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&s.allocator));
  }
  if (SUCCEEDED(hr)) hr = g_device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, g_pass_slots[0].allocator.Get(), nullptr, IID_PPV_ARGS(&g_pass_list));
  if (SUCCEEDED(hr)) hr = g_pass_list->Close();
  if (SUCCEEDED(hr)) hr = g_device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&g_pass_fence));
  if (SUCCEEDED(hr)) hr = g_device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&g_pass_sync_fence));
  if (SUCCEEDED(hr) && !g_pass_event) g_pass_event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
  if (FAILED(hr)) {
    g_pass_list.Reset();
    hsflog::Writef(LOG, "passthrough copy setup failed (0x%08lx)", hr);
    return false;
  }
  return true;
}

void DrainPassthroughLocked() {
  if (g_pass_fence && g_pass_fence_value > 0 && g_pass_fence->GetCompletedValue() < g_pass_fence_value) {
    if (g_pass_event && SUCCEEDED(g_pass_fence->SetEventOnCompletion(g_pass_fence_value, g_pass_event)))
      WaitForSingleObject(g_pass_event, 2000);
  }
}

bool EnsureProxyBuffersLocked(IDXGISwapChain* swap) {
  if (g_proxy_count > 0) return true;
  if (!g_device || !swap) return false;
  ComPtr<IDXGISwapChain1> sc1;
  DXGI_SWAP_CHAIN_DESC1 desc{};
  if (FAILED(swap->QueryInterface(IID_PPV_ARGS(&sc1))) || FAILED(sc1->GetDesc1(&desc))) return false;
  const UINT count = std::min<UINT>(desc.BufferCount, DXGI_MAX_SWAP_CHAIN_BUFFERS);
  if (count == 0) return false;
  D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_DEFAULT};
  D3D12_RESOURCE_DESC tex{};
  tex.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
  tex.Width = desc.Width;
  tex.Height = desc.Height;
  tex.DepthOrArraySize = 1;
  tex.MipLevels = 1;
  tex.Format = desc.Format;
  tex.SampleDesc.Count = 1;
  tex.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
  for (UINT i = 0; i < count; ++i) {
    const HRESULT hr = g_device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &tex, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&g_proxy[i]));
    if (FAILED(hr)) {
      hsflog::Writef(LOG, "native proxy back buffer %u/%u (%ux%u fmt %u) failed: 0x%08lx", i, count, desc.Width, desc.Height, static_cast<unsigned>(desc.Format), hr);
      for (auto& p : g_proxy) p.Reset();
      return false;
    }
  }
  g_proxy_count = count;
  g_width = desc.Width;
  g_height = desc.Height;
  g_format.store(desc.Format, std::memory_order_relaxed);
  g_allow_tearing = (desc.Flags & DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING) != 0;
  hsflog::Writef(LOG, "native proxy back buffers ready: %u at %ux%u, format %u (zero conversion, tearing %d)",
                 count, desc.Width, desc.Height, static_cast<unsigned>(desc.Format), g_allow_tearing ? 1 : 0);
  return true;
}

void DropProxyBuffersLocked() {
  DrainPassthroughLocked();
  for (auto& p : g_proxy) p.Reset();
  g_proxy_count = 0;
}

HRESULT CopyProxyToRealLocked(IDXGISwapChain* swap, UINT proxy_idx) {
  if (proxy_idx >= g_proxy_count || !g_proxy[proxy_idx] || !EnsurePassthroughLocked()) return E_FAIL;
  ComPtr<IDXGISwapChain3> sc3;
  if (FAILED(swap->QueryInterface(IID_PPV_ARGS(&sc3)))) return E_NOINTERFACE;
  const UINT real_idx = g_table.get_current_index(sc3.Get());
  ComPtr<ID3D12Resource> real_bb;
  HRESULT hr = g_table.get_buffer(swap, real_idx, IID_PPV_ARGS(&real_bb));
  if (FAILED(hr)) return hr;

  auto& slot = g_pass_slots[g_pass_slot_idx];
  const UINT64 completed = g_pass_fence->GetCompletedValue();
  if (completed == UINT64_MAX) return DXGI_ERROR_DEVICE_REMOVED;
  if (completed < slot.busy_until) {
    if (g_pass_event && SUCCEEDED(g_pass_fence->SetEventOnCompletion(slot.busy_until, g_pass_event)))
      WaitForSingleObject(g_pass_event, 200);
  }
  hr = slot.allocator->Reset();
  if (SUCCEEDED(hr)) hr = g_pass_list->Reset(slot.allocator.Get(), nullptr);
  if (FAILED(hr)) return hr;
  auto* list = g_pass_list.Get();
  Barrier(list, real_bb.Get(), D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_COPY_DEST);
  Barrier(list, g_proxy[proxy_idx].Get(), D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_COPY_SOURCE);
  list->CopyResource(real_bb.Get(), g_proxy[proxy_idx].Get());
  Barrier(list, g_proxy[proxy_idx].Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_PRESENT);
  Barrier(list, real_bb.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PRESENT);
  hr = list->Close();
  if (FAILED(hr)) return hr;
  if (g_render_queue && g_render_queue.Get() != g_queue.Get() && g_pass_sync_fence) {
    const UINT64 sync_val = ++g_pass_sync_value;
    if (SUCCEEDED(g_render_queue->Signal(g_pass_sync_fence.Get(), sync_val))) {
      g_queue->Wait(g_pass_sync_fence.Get(), sync_val);
    }
  }
  ID3D12CommandList* const lists[] = {list};
  g_queue->ExecuteCommandLists(1, lists);
  const UINT64 next = g_pass_fence_value + 1;
  hr = g_queue->Signal(g_pass_fence.Get(), next);
  if (SUCCEEDED(hr)) {
    g_pass_fence_value = next;
    slot.busy_until = next;
    g_pass_slot_idx = (g_pass_slot_idx + 1) % g_pass_slots.size();
  }
  return hr;
}

// High-precision wait until target_ms, interruptible immediately by g_wake_event (flush or abort).
void WaitUntilOrWake(HANDLE timer, double target_ms) {
  while (!g_abort_current.load(std::memory_order_acquire) && !g_flush_current.load(std::memory_order_acquire)) {
    const double remain_ms = target_ms - NowMs();
    if (remain_ms <= 0.0) return;
    if (remain_ms > 0.7 && timer != nullptr) {
      LARGE_INTEGER due{};
      // Relative 100ns units; wake ~0.5 ms early to spin accurately to the target.
      due.QuadPart = -static_cast<LONGLONG>((remain_ms - 0.5) * 10000.0);
      if (SetWaitableTimerEx(timer, &due, 0, nullptr, nullptr, nullptr, 0)) {
        HANDLE handles[2] = {timer, g_wake_event};
        const DWORD wait = WaitForMultipleObjects(2, handles, FALSE, 100);
        if (wait == WAIT_OBJECT_0 + 1) return;
      }
    } else {
      YieldProcessor();
    }
  }
}

void PacerLoop() {
  SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
  HANDLE timer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
  if (!timer) timer = CreateWaitableTimerW(nullptr, FALSE, nullptr);

  for (;;) {
    Packet pkt{};
    {
      std::unique_lock<std::mutex> lock(g_pacer_mutex);
      g_pacer_busy = false;
      g_pacer_idle_cv.notify_all();
      g_pacer_cv.wait(lock, [] { return g_pacer_stop || !g_packet_queue.empty(); });
      if (g_pacer_stop) break;
      pkt = g_packet_queue.front();
      g_packet_queue.pop_front();
      g_pacer_busy = true;
      g_pacer_idle_cv.notify_all();
      g_flush_current.store(false, std::memory_order_relaxed);
      if (g_wake_event) ResetEvent(g_wake_event);
    }

    IDXGISwapChain* const swap = g_swap.load(std::memory_order_acquire);
    if (!swap || !pkt.session || g_abort_current.load(std::memory_order_acquire)) continue;

    ComPtr<IDXGISwapChain3> sc3;
    if (FAILED(swap->QueryInterface(IID_PPV_ARGS(&sc3)))) continue;

    // Wait on the PacerThread until this frame's GPU evaluation finishes on render_queue,
    // so step 0..N present evenly on our independent HIGH-priority present_queue without bunching behind Frame N+1!
    if (pkt.eval_fence_value > 0 && g_render_queue && g_render_queue.Get() != g_queue.Get()) {
      const double t_ew0 = NowMs();
      pkt.session->WaitForEval(pkt.eval_fence_value, g_wake_event);
      g_last_pacer_eval_wait_ms.store(static_cast<float>(std::max(0.0, NowMs() - t_ew0)), std::memory_order_relaxed);
      if (g_abort_current.load(std::memory_order_acquire)) continue;
    }

    const bool bypass_gen = pkt.session->ShouldBypassInterpolation(pkt.ring_slot);
    const uint32_t total = pkt.gen_count + 1;  // 2 for 2x, 3 for 3x
    const double step_ms = std::clamp(pkt.period_ms / static_cast<double>(total), 1.5, 45.0);
    const double t_start = NowMs();
    const UINT present_flags = pkt.allow_tearing ? DXGI_PRESENT_ALLOW_TEARING : 0;

    for (uint32_t step = 0; step < total; ++step) {
      if (g_abort_current.load(std::memory_order_acquire)) break;
      if (step > 0) {
        WaitUntilOrWake(timer, t_start + static_cast<double>(step) * step_ms);
        if (g_abort_current.load(std::memory_order_acquire)) break;
        // If >1 full frame is already queued behind us, skip remaining gen frames and show real now.
        if (g_flush_current.load(std::memory_order_acquire) && step < pkt.gen_count) {
          step = pkt.gen_count;
        }
      }
      // On a scene cut (bypass_gen), repeat the clean new real frame on the exact step_ms beat
      // so neither stale generated frames nor 9ms/65ms cadence-break hitches occur.
      const bool is_gen = (step < pkt.gen_count);
      const int which = (!bypass_gen && is_gen) ? static_cast<int>(step) : -1;
      const UINT real_idx = g_table.get_current_index(sc3.Get());
      ComPtr<ID3D12Resource> real_bb;
      if (FAILED(g_table.get_buffer(swap, real_idx, IID_PPV_ARGS(&real_bb)))) break;
      if (FAILED(pkt.session->CopyRingTo(pkt.ring_slot, which, real_bb.Get(), g_queue.Get()))) break;
      if (pkt.frame_id != 0) {
        hsf::reflex2::SetApexShownFrame(pkt.frame_id);
        hsf::apex_reflex::Mark(is_gen ? hsf::apex_reflex::Marker::OutOfBandPresentStart
                                      : hsf::apex_reflex::Marker::PresentStart,
                               pkt.frame_id);
      }
      if (g_shown_cb) g_shown_cb(swap, g_queue.Get(), true);
      LARGE_INTEGER qpc0{}, qpc1{};
      const bool mark_real = !is_gen && hsf::sub2::CapturePresentIdentity();
      if (mark_real) QueryPerformanceCounter(&qpc0);
      t_in_real_present = true;
      HRESULT hr = g_table.present(swap, 0, present_flags);
      if (hr == DXGI_ERROR_INVALID_CALL && present_flags == DXGI_PRESENT_ALLOW_TEARING) {
        g_fullscreen.store(true, std::memory_order_release);
        hr = g_table.present(swap, 0, 0);
        static bool logged_fs_fallback = false;
        if (!logged_fs_fallback) {
          logged_fs_fallback = true;
          hsflog::Writef(LOG, "exclusive fullscreen detected: retrying paced Present without ALLOW_TEARING -> 0x%08x", static_cast<unsigned>(hr));
        }
      }
      t_in_real_present = false;
      if (mark_real) {
        QueryPerformanceCounter(&qpc1);
        hsf::sub2::MarkRealPresent(static_cast<uint64_t>(qpc0.QuadPart), static_cast<uint64_t>(qpc1.QuadPart));
      }
      if (pkt.frame_id != 0) {
        hsf::reflex2::SetApexShownFrame(0);
        hsf::apex_reflex::Mark(is_gen ? hsf::apex_reflex::Marker::OutOfBandPresentEnd
                                      : hsf::apex_reflex::Marker::PresentEnd,
                               pkt.frame_id);
      }
      if (g_meter_cb && SUCCEEDED(hr)) g_meter_cb(NowMs(), !is_gen);
      if (FAILED(hr)) {
        static int logged_fail = 0;
        if (logged_fail++ < 5) hsflog::Writef(LOG, "paced Present failed: 0x%08x (flags 0x%x)", static_cast<unsigned>(hr), present_flags);
        break;
      }
    }
  }

  if (timer) CloseHandle(timer);
  {
    std::lock_guard<std::mutex> lock(g_pacer_mutex);
    g_pacer_busy = false;
    g_pacer_idle_cv.notify_all();
  }
}

void EnsurePacerStarted() {
  std::lock_guard<std::mutex> lock(g_pacer_mutex);
  if (g_pacer_running) return;
  if (!g_wake_event) g_wake_event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
  g_pacer_stop = false;
  g_pacer_running = true;
  g_pacer_thread = std::thread(PacerLoop);
}

void DrainPacer(bool abort_current) {
  std::unique_lock<std::mutex> lock(g_pacer_mutex);
  if (!g_pacer_running) return;
  if (abort_current) g_abort_current.store(true, std::memory_order_release);
  else g_flush_current.store(true, std::memory_order_release);
  g_packet_queue.clear();
  if (g_wake_event) SetEvent(g_wake_event);
  g_pacer_idle_cv.wait(lock, [] { return !g_pacer_busy && g_packet_queue.empty(); });
  if (abort_current) g_abort_current.store(false, std::memory_order_release);
}

double g_flip_drain_pad_ms = 0.0;

double PaceGameThreadToBaseCap() {
  const uint32_t cap = g_base_cap_fps.load(std::memory_order_relaxed);
  if (cap == 0 && g_flip_drain_pad_ms <= 0.05) {
    g_pace_anchor_ms = NowMs();
    return 0.0;
  }
  const double base_period_ms = (cap > 0) ? (1000.0 / static_cast<double>(cap)) : g_smoothed_period_ms;
  const double period_ms = base_period_ms + g_flip_drain_pad_ms;
  const double t0 = NowMs();
  if (g_pace_anchor_ms <= 0.0 || (t0 - g_pace_anchor_ms) > std::max(100.0, period_ms * 3.0)) {
    g_pace_anchor_ms = t0;
    return 0.0;
  }
  const double target = g_pace_anchor_ms + period_ms;
  if (t0 >= target) {
    g_pace_anchor_ms = t0;
    return 0.0;
  }
  if (!g_game_pace_timer) {
    g_game_pace_timer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    if (!g_game_pace_timer) g_game_pace_timer = CreateWaitableTimerW(nullptr, FALSE, nullptr);
  }
  while (true) {
    const double rem = target - NowMs();
    if (rem <= 0.0) break;
    if (rem > 0.7 && g_game_pace_timer) {
      LARGE_INTEGER due{};
      due.QuadPart = -static_cast<LONGLONG>((rem - 0.5) * 10000.0);
      if (SetWaitableTimerEx(g_game_pace_timer, &due, 0, nullptr, nullptr, nullptr, 0)) {
        WaitForSingleObject(g_game_pace_timer, 100);
      }
    } else {
      YieldProcessor();
    }
  }
  g_pace_anchor_ms = target;
  return std::max(0.0, NowMs() - t0);
}

template <typename DirectPresent>
HRESULT HandlePresent(IDXGISwapChain* swap, UINT sync, UINT flags, DirectPresent&& direct_present) {
  if (g_shut.load(std::memory_order_acquire)) return S_OK;
  if (swap != g_swap.load(std::memory_order_acquire) || (flags & DXGI_PRESENT_TEST) != 0)
    return direct_present(sync, flags);

  const double now = NowMs();
  if (g_last_game_present_ms > 0.0) {
    const double dt = now - g_last_game_present_ms;
    if (dt >= 2.0 && dt <= 150.0) {
      // Clamp single-frame spikes AND post-hitch catch-up bursts so neither triggers death spirals or false baseCap snaps.
      const double clamped_dt = (g_smoothed_period_ms > 4.0)
                                    ? std::clamp(dt, g_smoothed_period_ms * 0.6, g_smoothed_period_ms * 1.6)
                                    : dt;
      g_smoothed_period_ms = g_smoothed_period_ms * 0.80 + clamped_dt * 0.20;
      if (g_smoothed_period_ms > 0.5) {
        g_smoothed_base_fps.store(static_cast<float>(1000.0 / g_smoothed_period_ms), std::memory_order_relaxed);
      }
      // Only fall back to measured period when driver GPU/CPU work is unavailable AND neither Reflex nor WaitPrevEval paced us.
      const double total_pace_wait = g_last_reflex_sleep_ms + g_last_wait_prev_ms;
      if (!g_has_driver_work && total_pace_wait < 1.5 && g_smoothed_period_ms > 0.5) {
        g_smoothed_work_ms = g_smoothed_period_ms;
        g_smoothed_uncapped_fps.store(static_cast<float>(1000.0 / g_smoothed_period_ms), std::memory_order_relaxed);
      }
    } else if (dt > 150.0) {
      g_smoothed_period_ms = 16.667;
      g_smoothed_work_ms = 16.667;
      g_has_driver_work = false;
      g_warmup_until_ms.store(now + 1500.0, std::memory_order_release);
      g_reset_gen.fetch_add(1, std::memory_order_acq_rel);
      hsf::apex_reflex::DiscardPendingReports();
    }
  }
  g_last_game_present_ms = now;

  const uint64_t frame_id = hsf::apex_reflex::CurrentFrameId();
  hsf::apex_reflex::FlushPendingPclPingForCurrentFrame(frame_id);
  hsf::apex_reflex::Mark(hsf::apex_reflex::Marker::SimulationEnd, frame_id);
  hsf::apex_reflex::Mark(hsf::apex_reflex::Marker::RenderSubmitStart, frame_id);

  if (g_pre_present_cb) {
    ID3D12Resource* cur_proxy = nullptr;
    {
      std::lock_guard<std::mutex> lock(g_proxy_mutex);
      const UINT idx = g_game_index.load(std::memory_order_relaxed);
      if (idx < g_proxy_count) cur_proxy = g_proxy[idx].Get();
    }
    if (cur_proxy) g_pre_present_cb(cur_proxy);
  }
  hsf::apex_reflex::Mark(hsf::apex_reflex::Marker::RenderSubmitEnd, frame_id);

  PendingFrame pf = g_pending;
  g_pending = {};

  auto finish_game_frame = [](bool is_apex_fg) {
    float lat_ms = -1.f;
    float driver_work_ms = -1.f;
    hsf::apex_reflex::LatencyBreakdown bd{};
    if (hsf::apex_reflex::PollLatencyMs(lat_ms, &driver_work_ms, &bd)) {
      g_reflex_pipeline_ms.store(lat_ms, std::memory_order_relaxed);
      g_last_breakdown = bd;
      if (is_apex_fg && bd.pipe_ms > 0.f && bd.sim_ms >= 0.f && bd.queue_ms >= 0.f && bd.pres_ms >= 0.f) {
        const double backlog = static_cast<double>(bd.pipe_ms) -
                               (static_cast<double>(bd.sim_ms) + static_cast<double>(bd.queue_ms) + static_cast<double>(bd.pres_ms));
        if (backlog > 4.0) {
          // GPU flip queue is creeping ahead of display drain: add a gentle per-frame breath to drain it.
          g_flip_drain_pad_ms = std::clamp(g_flip_drain_pad_ms + 0.15, 0.25, 2.0);
        } else if (backlog < 2.0 && g_flip_drain_pad_ms > 0.0) {
          g_flip_drain_pad_ms = std::max(0.0, g_flip_drain_pad_ms - 0.10);
        }
      } else if (!is_apex_fg) {
        g_flip_drain_pad_ms = 0.0;
      }
      if (driver_work_ms >= 1.5f && driver_work_ms <= 120.f) {
        g_has_driver_work = true;
        // Always trust NVAPI's hardware max(CPU, GPU active) work time (+4% pad) so baseCap / WaitPrevEval never cause a death spiral.
        const double padded = static_cast<double>(driver_work_ms) * 1.04;
        const double total_pace_wait = g_last_reflex_sleep_ms + g_last_wait_prev_ms;
        const double effective = (total_pace_wait >= 1.0) ? std::min(g_smoothed_period_ms, padded) : padded;
        if (effective > 1.0) {
          g_smoothed_work_ms = g_smoothed_work_ms * 0.70 + effective * 0.30;
          g_smoothed_uncapped_fps.store(static_cast<float>(1000.0 / g_smoothed_work_ms), std::memory_order_relaxed);
        }
      }
    }
    g_last_reflex_sleep_ms = 0.0;
    if (is_apex_fg) {
      // Do NOT call NvAPI_D3D_Sleep() while PacerLoop is pacing generated+real presents on a background thread:
      // NVAPI waits for PacerLoop's delayed PresentEnd (+step_ms), creating a 2x slowdown feedback loop.
      // WaitPrevEval() already enforces strict queue-depth-1; pace baseCap cleanly via high-res waitable timer.
      g_last_reflex_sleep_ms = PaceGameThreadToBaseCap();
    } else {
      g_pace_anchor_ms = 0.0;
      if (g_reflex_sleep_on.load(std::memory_order_relaxed)) {
        const double t_sleep0 = NowMs();
        hsf::apex_reflex::Sleep();
        g_last_reflex_sleep_ms = std::max(0.0, NowMs() - t_sleep0);
      }
    }
    const double diag_now = NowMs();
    if (diag_now - g_last_pcl_diag_ms >= 2000.0) {
      g_last_pcl_diag_ms = diag_now;
      const double bk_ms = (g_last_breakdown.pipe_ms > 0.f && g_last_breakdown.sim_ms >= 0.f &&
                            g_last_breakdown.queue_ms >= 0.f && g_last_breakdown.pres_ms >= 0.f)
                               ? std::max(0.0, static_cast<double>(g_last_breakdown.pipe_ms) -
                                                   (static_cast<double>(g_last_breakdown.sim_ms) +
                                                    static_cast<double>(g_last_breakdown.queue_ms) +
                                                    static_cast<double>(g_last_breakdown.pres_ms)))
                               : 0.0;
      hsflog::Writef("APEX_PCL",
                     "fg=%d pipe=%.1fms sim=%.1fms q=%.1fms pres=%.1fms bk=%.1fms pad=%.2fms gpu=%.1fms waitPrev=%.1fms pace=%.1fms evalWait=%.1fms base=%.1f uncap=%.1f cap=%u",
                     is_apex_fg ? 1 : 0, g_last_breakdown.pipe_ms, g_last_breakdown.sim_ms, g_last_breakdown.queue_ms,
                     g_last_breakdown.pres_ms, bk_ms, g_flip_drain_pad_ms, g_last_breakdown.gpu_ms,
                     g_last_wait_prev_ms, g_last_reflex_sleep_ms,
                     g_last_pacer_eval_wait_ms.load(std::memory_order_relaxed),
                     g_smoothed_base_fps.load(std::memory_order_relaxed),
                     g_smoothed_uncapped_fps.load(std::memory_order_relaxed),
                     g_base_cap_fps.load(std::memory_order_relaxed));
    }
    const uint64_t next_id = hsf::apex_reflex::NextFrameId();
    hsf::apex_reflex::Mark(hsf::apex_reflex::Marker::SimulationStart, next_id);
    hsf::apex_reflex::FlushPendingPclPing(next_id);
  };

  if (pf.valid && pf.session != nullptr && pf.gen_count >= 1) {
    EnsurePacerStarted();
    {
      std::lock_guard<std::mutex> lock(g_pacer_mutex);
      const bool async_q = g_render_queue && g_render_queue.Get() != g_queue.Get();
      const bool use_tearing = g_allow_tearing && !g_fullscreen.load(std::memory_order_acquire);
      const Packet new_pkt = {pf.session, pf.ring_slot, pf.gen_count, g_smoothed_period_ms, use_tearing, frame_id, pf.eval_fence_value};
      if (!async_q) {
        if (g_pacer_busy) {
          g_flush_current.store(true, std::memory_order_release);
          if (g_wake_event) SetEvent(g_wake_event);
        }
        g_packet_queue.clear();
        g_packet_queue.push_back(new_pkt);
      } else {
        // With an independent present_queue, GameThread submits Frame N+2 while PacerLoop paces Frame N
        // and Frame N+1 is rendering on render_queue. Keep a 2-slot FIFO so N+1 is never dropped and N is never flushed early.
        if (g_packet_queue.size() >= 2) {
          if (g_pacer_busy) {
            g_flush_current.store(true, std::memory_order_release);
            if (g_wake_event) SetEvent(g_wake_event);
          }
          while (g_packet_queue.size() >= 2) g_packet_queue.pop_front();
        }
        g_packet_queue.push_back(new_pkt);
      }
    }
    g_pacer_cv.notify_one();

    const UINT count = g_proxy_count > 0 ? g_proxy_count : 1;
    g_game_index.store((g_game_index.load(std::memory_order_relaxed) + 1) % count, std::memory_order_relaxed);
    const double t_wait0 = NowMs();
    pf.session->WaitPrevEval();
    {
      std::unique_lock<std::mutex> lock(g_pacer_mutex);
      g_pacer_idle_cv.wait_for(lock, std::chrono::milliseconds(50), [] {
        return !g_pacer_running || g_pacer_stop || g_packet_queue.empty();
      });
    }
    g_last_wait_prev_ms = std::max(0.0, NowMs() - t_wait0);
    finish_game_frame(true);
    return S_OK;
  }

  // Passthrough (Apex OFF, reset frame, or no inputs): drain any prior paced packet first, then copy & present directly.
  DrainPacer(false);
  HRESULT hr = S_OK;
  {
    std::lock_guard<std::mutex> lock(g_proxy_mutex);
    if (g_proxy_count > 0) {
      const UINT idx = g_game_index.load(std::memory_order_relaxed);
      CopyProxyToRealLocked(swap, idx);
      g_game_index.store((idx + 1) % g_proxy_count, std::memory_order_relaxed);
    }
  }
  // Mark PresentStart BEFORE g_shown_cb so Reflex 2 Frame Warp reads the current frame's
  // SimulationStart/InputSample ref_qpc on multi-threaded present pools (not the worker's
  // previous frame from 4-5 presents ago, which inflated TurnSaved and clamped TL to 1 ms).
  hsf::apex_reflex::Mark(hsf::apex_reflex::Marker::PresentStart, frame_id);
  if (g_shown_cb) g_shown_cb(swap, g_queue.Get(), false);
  LARGE_INTEGER pass_qpc0{}, pass_qpc1{};
  const bool mark_pass_real = hsf::sub2::CapturePresentIdentity();
  if (mark_pass_real) QueryPerformanceCounter(&pass_qpc0);
  t_in_real_present = true;
  hr = direct_present(sync, flags);
  t_in_real_present = false;
  hsf::apex_reflex::Mark(hsf::apex_reflex::Marker::PresentEnd, frame_id);
  if (mark_pass_real) {
    QueryPerformanceCounter(&pass_qpc1);
    hsf::sub2::MarkRealPresent(static_cast<uint64_t>(pass_qpc0.QuadPart), static_cast<uint64_t>(pass_qpc1.QuadPart));
  }
  if (g_meter_cb && SUCCEEDED(hr)) g_meter_cb(NowMs(), true);
  g_last_wait_prev_ms = 0.0;
  finish_game_frame(false);
  return hr;
}

HRESULT STDMETHODCALLTYPE HookPresent(IDXGISwapChain* swap, UINT sync, UINT flags) {
  return HandlePresent(swap, sync, flags, [&](UINT s, UINT f) { return g_table.present(swap, s, f); });
}

HRESULT STDMETHODCALLTYPE HookPresent1(IDXGISwapChain1* swap, UINT sync, UINT flags, const DXGI_PRESENT_PARAMETERS* params) {
  return HandlePresent(swap, sync, flags, [&](UINT s, UINT f) { return g_table.present1(swap, s, f, params); });
}

HRESULT STDMETHODCALLTYPE HookGetBuffer(IDXGISwapChain* swap, UINT index, REFIID riid, void** out) {
  if (!t_in_real_present && g_active.load(std::memory_order_acquire) && swap == g_swap.load(std::memory_order_acquire) && out != nullptr) {
    std::lock_guard<std::mutex> lock(g_proxy_mutex);
    if (EnsureProxyBuffersLocked(swap)) {
      return index < g_proxy_count ? g_proxy[index]->QueryInterface(riid, out) : DXGI_ERROR_INVALID_CALL;
    }
  }
  return g_table.get_buffer(swap, index, riid, out);
}

UINT STDMETHODCALLTYPE HookGetCurrentBackBufferIndex(IDXGISwapChain3* swap) {
  if (!t_in_real_present && g_active.load(std::memory_order_acquire) && static_cast<IDXGISwapChain*>(swap) == g_swap.load(std::memory_order_acquire)) {
    return g_game_index.load(std::memory_order_relaxed);
  }
  return g_table.get_current_index(swap);
}

HRESULT STDMETHODCALLTYPE HookSetFullscreenState(IDXGISwapChain* swap, BOOL fullscreen, IDXGIOutput* target) {
  if (swap != g_swap.load(std::memory_order_acquire)) return g_table.set_fullscreen(swap, fullscreen, target);
  DrainPacer(true);
  g_pending = {};
  const HRESULT hr = g_table.set_fullscreen(swap, fullscreen, target);
  if (SUCCEEDED(hr)) g_fullscreen.store(fullscreen != FALSE, std::memory_order_release);
  return hr;
}

HRESULT STDMETHODCALLTYPE HookResizeBuffers(IDXGISwapChain* swap, UINT count, UINT width, UINT height, DXGI_FORMAT format, UINT flags) {
  if (swap != g_swap.load(std::memory_order_acquire)) return g_table.resize(swap, count, width, height, format, flags);
  DrainPacer(true);
  g_pending = {};
  {
    std::lock_guard<std::mutex> lock(g_proxy_mutex);
    DropProxyBuffersLocked();
  }
  const HRESULT hr = g_table.resize(swap, count, width, height, format, flags);
  if (SUCCEEDED(hr)) {
    g_game_index.store(0, std::memory_order_relaxed);
    g_last_game_present_ms = 0.0;
    g_smoothed_period_ms = 16.667;
    g_smoothed_work_ms = 16.667;
    g_has_driver_work = false;
    g_warmup_until_ms.store(NowMs() + 2000.0, std::memory_order_release);
    g_reset_gen.fetch_add(1, std::memory_order_acq_rel);
    hsf::apex_reflex::DiscardPendingReports();
    std::lock_guard<std::mutex> lock(g_proxy_mutex);
    g_allow_tearing = (flags & DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING) != 0;
    if (format != DXGI_FORMAT_UNKNOWN) g_format.store(format, std::memory_order_relaxed);
  }
  return hr;
}

HRESULT STDMETHODCALLTYPE HookResizeBuffers1(IDXGISwapChain3* swap, UINT count, UINT width, UINT height, DXGI_FORMAT format, UINT flags, const UINT* masks, IUnknown* const* queues) {
  if (static_cast<IDXGISwapChain*>(swap) != g_swap.load(std::memory_order_acquire))
    return g_table.resize1(swap, count, width, height, format, flags, masks, queues);
  DrainPacer(true);
  g_pending = {};
  {
    std::lock_guard<std::mutex> lock(g_proxy_mutex);
    DropProxyBuffersLocked();
  }
  std::array<IUnknown*, DXGI_MAX_SWAP_CHAIN_BUFFERS> mapped_queues{};
  IUnknown* const* use_queues = queues;
  if (queues != nullptr && g_queue) {
    const UINT n = (count > 0 && count <= DXGI_MAX_SWAP_CHAIN_BUFFERS) ? count : DXGI_MAX_SWAP_CHAIN_BUFFERS;
    for (UINT i = 0; i < n; ++i) mapped_queues[i] = queues[i] ? g_queue.Get() : nullptr;
    use_queues = mapped_queues.data();
  }
  const HRESULT hr = g_table.resize1(swap, count, width, height, format, flags, masks, use_queues);
  if (SUCCEEDED(hr)) {
    g_game_index.store(0, std::memory_order_relaxed);
    g_last_game_present_ms = 0.0;
    g_smoothed_period_ms = 16.667;
    g_smoothed_work_ms = 16.667;
    g_has_driver_work = false;
    g_warmup_until_ms.store(NowMs() + 2000.0, std::memory_order_release);
    g_reset_gen.fetch_add(1, std::memory_order_acq_rel);
    hsf::apex_reflex::DiscardPendingReports();
    std::lock_guard<std::mutex> lock(g_proxy_mutex);
    g_allow_tearing = (flags & DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING) != 0;
    if (format != DXGI_FORMAT_UNKNOWN) g_format.store(format, std::memory_order_relaxed);
  }
  return hr;
}

}  // namespace

bool Attach(IDXGISwapChain* native_swap, ID3D12CommandQueue* present_queue, ShownCallback shown_cb, MeterCallback meter_cb, PrePresentCallback pre_present_cb, ID3D12CommandQueue* render_queue) {
  if (!native_swap || !present_queue) return false;
  DrainPacer(true);
  g_pending = {};

  ComPtr<ID3D12Device> dev;
  if (FAILED(present_queue->GetDevice(IID_PPV_ARGS(&dev)))) return false;

  {
    std::lock_guard<std::mutex> lock(g_proxy_mutex);
    DropProxyBuffersLocked();
    g_device = dev;
    g_queue = present_queue;
    g_render_queue = render_queue ? render_queue : present_queue;
    g_shown_cb = shown_cb;
    g_meter_cb = meter_cb;
    g_pre_present_cb = pre_present_cb;
    g_game_index.store(0, std::memory_order_relaxed);
    g_last_game_present_ms = 0.0;
  }

  void** const table = *reinterpret_cast<void***>(native_swap);
  if (g_table.table != table) {
    if (g_table.table == nullptr) {
      g_table.present = reinterpret_cast<PresentFn>(table[SLOT_PRESENT]);
      g_table.get_buffer = reinterpret_cast<GetBufferFn>(table[SLOT_GET_BUFFER]);
      g_table.set_fullscreen = reinterpret_cast<SetFullscreenStateFn>(table[SLOT_SET_FULLSCREEN]);
      g_table.resize = reinterpret_cast<ResizeBuffersFn>(table[SLOT_RESIZE_BUFFERS]);
      g_table.present1 = reinterpret_cast<Present1Fn>(table[SLOT_PRESENT1]);
      g_table.get_current_index = reinterpret_cast<GetCurrentBackBufferIndexFn>(table[SLOT_GET_CURRENT_INDEX]);
      g_table.resize1 = reinterpret_cast<ResizeBuffers1Fn>(table[SLOT_RESIZE_BUFFERS1]);
      const bool ok = WriteSlot(table, SLOT_PRESENT, reinterpret_cast<void*>(&HookPresent)) &&
                      WriteSlot(table, SLOT_GET_BUFFER, reinterpret_cast<void*>(&HookGetBuffer)) &&
                      WriteSlot(table, SLOT_SET_FULLSCREEN, reinterpret_cast<void*>(&HookSetFullscreenState)) &&
                      WriteSlot(table, SLOT_RESIZE_BUFFERS, reinterpret_cast<void*>(&HookResizeBuffers)) &&
                      WriteSlot(table, SLOT_PRESENT1, reinterpret_cast<void*>(&HookPresent1)) &&
                      WriteSlot(table, SLOT_GET_CURRENT_INDEX, reinterpret_cast<void*>(&HookGetCurrentBackBufferIndex)) &&
                      WriteSlot(table, SLOT_RESIZE_BUFFERS1, reinterpret_cast<void*>(&HookResizeBuffers1));
      hsflog::Writef(LOG, "attached paced native presenter on swap chain table %p: %d", static_cast<void*>(table), ok ? 1 : 0);
      if (!ok) return false;
      g_table.table = table;
    }
  }

  BOOL fs = FALSE;
  if (SUCCEEDED(native_swap->GetFullscreenState(&fs, nullptr))) g_fullscreen.store(fs != FALSE, std::memory_order_release);
  g_swap.store(native_swap, std::memory_order_release);
  g_active.store(true, std::memory_order_release);

  {
    std::lock_guard<std::mutex> lock(g_proxy_mutex);
    EnsureProxyBuffersLocked(native_swap);
  }
  hsf::sub2::RegisterPresentIdentity();
  if (hsf::apex_reflex::Init(dev.Get())) {
    hsf::apex_reflex::Configure(true, true, 0);
    hsf::apex_reflex::Mark(hsf::apex_reflex::Marker::SimulationStart, hsf::apex_reflex::CurrentFrameId());
    DXGI_SWAP_CHAIN_DESC sc_desc{};
    if (SUCCEEDED(native_swap->GetDesc(&sc_desc)) && sc_desc.OutputWindow != nullptr) {
      hsf::apex_reflex::StartPclPing(sc_desc.OutputWindow);
    }
  }
  return true;
}

void SetPendingFrame(hsf::apex::Session* session, uint32_t ring_slot, uint32_t gen_count, uint64_t eval_fence_value) {
  g_pending = {session, ring_slot, gen_count, session != nullptr && gen_count >= 1, eval_fence_value};
}

void SetReflexSleep(bool enabled) { g_reflex_sleep_on.store(enabled, std::memory_order_relaxed); }
void SetBaseCapFps(uint32_t fps) { g_base_cap_fps.store(fps, std::memory_order_relaxed); }
float GetReflexPipelineMs() { return g_reflex_pipeline_ms.load(std::memory_order_relaxed); }
float SmoothedBaseFps() { return g_smoothed_base_fps.load(std::memory_order_relaxed); }
float SmoothedUncappedFps() { return g_smoothed_uncapped_fps.load(std::memory_order_relaxed); }
uint32_t ResetGeneration() { return g_reset_gen.load(std::memory_order_acquire); }
bool InWarmup() { return NowMs() < g_warmup_until_ms.load(std::memory_order_acquire); }

void Drain() {
  g_pending = {};
  DrainPacer(true);
}

void Shutdown(bool process_exiting) {
  g_shut.store(true, std::memory_order_release);
  if (!process_exiting) {
    hsf::apex_reflex::Shutdown();
    hsf::sub2::UnregisterPresentIdentity();
  }
  g_active.store(false, std::memory_order_release);
  g_pending = {};
  g_abort_current.store(true, std::memory_order_release);
  {
    std::lock_guard<std::mutex> lock(g_pacer_mutex);
    g_pacer_stop = true;
    g_packet_queue.clear();
    if (g_wake_event) SetEvent(g_wake_event);
  }
  g_pacer_cv.notify_all();
  if (g_pacer_thread.joinable()) {
    if (process_exiting) g_pacer_thread.detach();
    else g_pacer_thread.join();
  }
  {
    std::lock_guard<std::mutex> lock(g_pacer_mutex);
    g_pacer_running = false;
  }
  if (!process_exiting) {
    std::lock_guard<std::mutex> lock(g_proxy_mutex);
    DropProxyBuffersLocked();
    g_pass_list.Reset();
    for (auto& s : g_pass_slots) s.allocator.Reset();
    g_pass_fence.Reset();
    if (g_pass_event) {
      CloseHandle(g_pass_event);
      g_pass_event = nullptr;
    }
    if (g_wake_event) {
      CloseHandle(g_wake_event);
      g_wake_event = nullptr;
    }
    if (g_game_pace_timer) {
      CloseHandle(g_game_pace_timer);
      g_game_pace_timer = nullptr;
    }
    g_pass_sync_fence.Reset();
    g_render_queue.Reset();
    g_queue.Reset();
    g_device.Reset();
  }
}

bool Active() { return g_active.load(std::memory_order_acquire); }
DXGI_FORMAT SwapFormat() { return g_format.load(std::memory_order_relaxed); }

}  // namespace hsf::apex_present
