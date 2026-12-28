// Offline verification of Apex ANR FG native FP16 scRGB + paced non-blocking presentation (2x and 3x + ResizeBuffers).
#include "../src/apex_fg.h"
#include "../src/apex_present.h"
#include "../src/hsf_log.h"
#include "../src/sl_bring.h"

#include <dxgi1_6.h>
#include <wrl/client.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <mutex>
#include <vector>

namespace {

using Microsoft::WRL::ComPtr;
constexpr auto READ = D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE;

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

struct Sample {
  double ms;
  bool is_real;
};

std::mutex g_meter_lock;
std::vector<Sample> g_samples;

void Meter(double now_ms, bool is_real) {
  std::lock_guard<std::mutex> lock(g_meter_lock);
  g_samples.push_back({now_ms, is_real});
}

void WaitUntil(double target_ms) {
  while (NowMs() < target_ms) {
    const double rem = target_ms - NowMs();
    if (rem > 2.0) Sleep(1);
    else YieldProcessor();
  }
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
  using namespace hsf;
  if (argc != 3) {
    std::puts("usage: apex_pacing_test <provider DLL> <log file>");
    return 2;
  }
  constexpr UINT WIDTH = 1280, HEIGHT = 720;
  hsflog::Open(argv[2]);

  ComPtr<IDXGIFactory6> factory;
  ComPtr<ID3D12Device> device;
  ComPtr<ID3D12CommandQueue> queue;
  ComPtr<ID3D12CommandAllocator> alloc;
  ComPtr<ID3D12GraphicsCommandList> list;
  ComPtr<ID3D12Fence> fence;
  if (FAILED(CreateDXGIFactory2(0, IID_PPV_ARGS(&factory))) ||
      FAILED(D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&device)))) {
    std::puts("FAIL: D3D12 device/factory creation failed");
    return 2;
  }
  const D3D12_COMMAND_QUEUE_DESC qdesc{D3D12_COMMAND_LIST_TYPE_DIRECT};
  if (FAILED(device->CreateCommandQueue(&qdesc, IID_PPV_ARGS(&queue))) ||
      FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&alloc))) ||
      FAILED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc.Get(), nullptr, IID_PPV_ARGS(&list))) ||
      FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)))) {
    std::puts("FAIL: queue/list/fence creation failed");
    return 2;
  }

  const HWND hwnd = CreateWindowExW(0, L"STATIC", L"Apex Pacing Test", WS_OVERLAPPEDWINDOW, 0, 0, WIDTH, HEIGHT,
                                    nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
  if (!hwnd) return 2;

  BOOL tearing = FALSE;
  factory->CheckFeatureSupport(DXGI_FEATURE_PRESENT_ALLOW_TEARING, &tearing, sizeof(tearing));
  DXGI_SWAP_CHAIN_DESC1 sc_desc{};
  sc_desc.Width = WIDTH;
  sc_desc.Height = HEIGHT;
  sc_desc.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
  sc_desc.SampleDesc.Count = 1;
  sc_desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
  sc_desc.BufferCount = 3;
  sc_desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
  sc_desc.Flags = tearing ? DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING : 0;

  ComPtr<IDXGISwapChain1> sc1;
  ComPtr<IDXGISwapChain3> swap;
  if (FAILED(factory->CreateSwapChainForHwnd(queue.Get(), hwnd, &sc_desc, nullptr, nullptr, &sc1)) ||
      FAILED(sc1.As(&swap))) {
    std::puts("FAIL: CreateSwapChainForHwnd FP16 failed");
    DestroyWindow(hwnd);
    return 2;
  }
  swap->SetColorSpace1(DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709);

  if (!apex_present::Attach(swap.Get(), queue.Get(), nullptr, &Meter)) {
    std::puts("FAIL: apex_present::Attach failed");
    DestroyWindow(hwnd);
    return 1;
  }
  if (apex_present::SwapFormat() != DXGI_FORMAT_R16G16B16A16_FLOAT) {
    std::puts("FAIL: swap format is not native FP16");
    return 1;
  }

  // Create motion & depth inputs.
  D3D12_RESOURCE_DESC rdesc{};
  rdesc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
  rdesc.Width = WIDTH;
  rdesc.Height = HEIGHT;
  rdesc.DepthOrArraySize = 1;
  rdesc.MipLevels = 1;
  rdesc.SampleDesc.Count = 1;
  const D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_DEFAULT};
  ComPtr<ID3D12Resource> motion, depth;
  rdesc.Format = DXGI_FORMAT_R16G16_FLOAT;
  if (FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &rdesc, READ, nullptr, IID_PPV_ARGS(&motion)))) return 2;
  rdesc.Format = DXGI_FORMAT_R32_FLOAT;
  if (FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &rdesc, READ, nullptr, IID_PPV_ARGS(&depth)))) return 2;

  apex::Provider provider;
  if (!provider.Init(argv[1], device.Get(), false)) {
    std::printf("FAIL: provider init failed: %s\n", provider.LastError());
    return 1;
  }

  ComPtr<ID3D12Resource> bb0;
  if (FAILED(swap->GetBuffer(0, IID_PPV_ARGS(&bb0)))) return 2;
  if (bb0->GetDesc().Format != DXGI_FORMAT_R16G16B16A16_FLOAT) {
    std::puts("FAIL: proxy buffer format mismatch");
    return 1;
  }

  slbring::FrameFeed feed;
  feed.device = device.Get();
  feed.queue = queue.Get();
  feed.back_buffer = bb0.Get();
  feed.motion = motion.Get();
  feed.depth = depth.Get();
  feed.scale[0] = feed.scale[1] = 1.0f;
  feed.colour_space = DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709;

  apex::Session session;
  if (!session.Init(provider, feed, WIDTH, HEIGHT)) {
    std::puts("FAIL: session init failed");
    return 1;
  }

  UINT64 fence_val = 0;
  HANDLE fence_ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
  const auto submit_and_wait = [&] {
    if (FAILED(list->Close())) return false;
    ID3D12CommandList* const lists[] = {list.Get()};
    queue->ExecuteCommandLists(1, lists);
    if (FAILED(queue->Signal(fence.Get(), ++fence_val))) return false;
    if (FAILED(fence->SetEventOnCompletion(fence_val, fence_ev))) return false;
    if (WaitForSingleObject(fence_ev, 5000) != WAIT_OBJECT_0) return false;
    return SUCCEEDED(alloc->Reset()) && SUCCEEDED(list->Reset(alloc.Get(), nullptr));
  };

  auto run_mode = [&](const char* label, unsigned gen_frames, double PERIOD_MS) -> bool {
    {
      std::lock_guard<std::mutex> lock(g_meter_lock);
      g_samples.clear();
    }
    constexpr int TOTAL_REAL = 35;

    double present_sum = 0.0, present_max = 0.0;
    double t0 = NowMs();
    for (int f = 0; f < TOTAL_REAL; ++f) {
      if (f == 1) t0 = NowMs();
      const UINT idx = swap->GetCurrentBackBufferIndex();
      ComPtr<ID3D12Resource> bb;
      if (FAILED(swap->GetBuffer(idx, IID_PPV_ARGS(&bb)))) return false;
      feed.back_buffer = bb.Get();
      const auto rec = session.Record(list.Get(), feed, motion.Get(), READ, depth.Get(), false, f == 0, gen_frames);
      if (!submit_and_wait() || rec.result == apex::FrameResult::failed) {
        std::printf("FAIL: %s frame %d record failed\n", label, f);
        return false;
      }
      if (rec.result == apex::FrameResult::generated) {
        apex_present::SetPendingFrame(&session, rec.slot, rec.gen_count);
      } else {
        apex_present::SetPendingFrame(nullptr, 0, 0);
      }
      const double p_start = NowMs();
      const HRESULT hr = swap->Present(0, tearing ? DXGI_PRESENT_ALLOW_TEARING : 0);
      const double p_ms = NowMs() - p_start;
      if (FAILED(hr)) {
        std::printf("FAIL: %s Present failed 0x%08lx\n", label, hr);
        return false;
      }
      if (f >= 5) {
        present_sum += p_ms;
        present_max = std::max(present_max, p_ms);
      }
      if (f >= 1) WaitUntil(t0 + static_cast<double>(f) * PERIOD_MS);
    }
    Sleep(30);  // let last paced frame finish
    apex_present::Drain();

    std::vector<Sample> copy;
    {
      std::lock_guard<std::mutex> lock(g_meter_lock);
      copy = g_samples;
    }
    // Skip first 5 warmup real frames.
    size_t start_idx = 0;
    int reals_seen = 0;
    for (size_t i = 0; i < copy.size(); ++i) {
      if (copy[i].is_real && ++reals_seen == 6) {
        start_idx = i;
        break;
      }
    }
    std::vector<double> intervals;
    int steady_reals = 0, steady_total = 0;
    for (size_t i = start_idx + 1; i < copy.size(); ++i) {
      intervals.push_back(copy[i].ms - copy[i - 1].ms);
      ++steady_total;
      if (copy[i].is_real) ++steady_reals;
    }
    if (intervals.size() < 10) {
      std::printf("FAIL: %s too few output frames (%zu)\n", label, intervals.size());
      return false;
    }
    const double span_s = (copy.back().ms - copy[start_idx].ms) / 1000.0;
    const double real_fps = static_cast<double>(steady_reals) / span_s;
    const double out_fps = static_cast<double>(steady_total) / span_s;
    std::sort(intervals.begin(), intervals.end());
    const double p10 = intervals[intervals.size() / 10];
    const double p50 = intervals[intervals.size() / 2];
    const double p90 = intervals[(intervals.size() * 9) / 10];
    const double expected_dt = PERIOD_MS / static_cast<double>(gen_frames + 1);
    const double present_avg = present_sum / static_cast<double>(TOTAL_REAL - 5);

    std::printf("%s: real=%.1f FPS, out=%.1f FPS (ratio=%.2fx), game_Present avg=%.3f ms max=%.3f ms, out_dt p10=%.2f p50=%.2f p90=%.2f ms (target %.2f ms)\n",
                label, real_fps, out_fps, out_fps / std::max(real_fps, 0.1), present_avg, present_max, p10, p50, p90, expected_dt);

    const bool ok = present_avg < 2.0 &&
                    real_fps > (1000.0 / PERIOD_MS) * 0.85 &&
                    out_fps > real_fps * (static_cast<double>(gen_frames + 1) * 0.90) &&
                    std::abs(p50 - expected_dt) < 2.5 &&
                    (p90 - p10) < 4.5;
    if (!ok) std::printf("FAIL: %s pacing or game-thread latency outside tolerance\n", label);
    return ok;
  };

  const bool ok_2x = run_mode("APEX_2X", 1, 22.222);
  const bool ok_3x = run_mode("APEX_3X", 2, 27.778);
  const bool ok_4x = run_mode("APEX_4X", 3, 36.0);
  const bool ok_6x = run_mode("APEX_6X", 5, 55.556);

  // Also test ResizeBuffers mid-stream.
  apex_present::Drain();
  session.DrainCopies();
  bb0.Reset();
  const HRESULT resize_hr = swap->ResizeBuffers(3, WIDTH, HEIGHT, DXGI_FORMAT_R16G16B16A16_FLOAT, sc_desc.Flags);
  std::printf("RESIZE_FP16: 0x%08lx\n", resize_hr);

  apex_present::Shutdown(false);
  CloseHandle(fence_ev);
  DestroyWindow(hwnd);
  return (ok_2x && ok_3x && ok_4x && ok_6x && SUCCEEDED(resize_hr)) ? 0 : 1;
}
