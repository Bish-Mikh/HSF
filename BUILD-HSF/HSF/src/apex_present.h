// Native FP16 proxy back-buffer ring + dedicated high-precision paced presenter thread for Apex ANR FG.
// Keeps the swap chain in its native format (e.g. R16G16B16A16_FLOAT scRGB) with zero colour-space conversion,
// never blocks the game's render thread for generated frames, and spaces generated + real frames evenly at T/N.
#pragma once

#include <d3d12.h>
#include <dxgi1_4.h>

#include <cstdint>

namespace hsf::apex {
class Session;
}

namespace hsf::apex_present {

using ShownCallback = void (*)(void* swap_chain, void* queue, bool generating);
using MeterCallback = void (*)(double now_ms, bool is_real);
// Optional callback invoked inside Present() on the game thread with the current proxy back buffer (in PRESENT state,
// AFTER ReShade has drawn its ImGui menu and overlays). May call SetPendingFrame() before the pacer runs.
using PrePresentCallback = void (*)(ID3D12Resource* current_proxy_bb);

// Hooks the native DXGI swap chain (under ReShade, or directly when no wrapper is present) and creates
// matching native-format proxy back buffers for the game/ReShade to render into.
bool Attach(IDXGISwapChain* native_swap, ID3D12CommandQueue* present_queue, ShownCallback shown_cb, MeterCallback meter_cb, PrePresentCallback pre_present_cb = nullptr, ID3D12CommandQueue* render_queue = nullptr);

// Called from sl_bring::FeedFrame() right before Present() on the game thread.
// Registers the ring slot and generated frame count (1 for 2x, 2 for 3x, ... 5 for 6x) produced by Apex for this frame.
void SetPendingFrame(hsf::apex::Session* session, uint32_t ring_slot, uint32_t gen_count, uint64_t eval_fence_value = 0);

// Enable/disable direct NVAPI Reflex Sleep at the end of game Present().
void SetReflexSleep(bool enabled);
void SetBaseCapFps(uint32_t fps);

// Latest driver Reflex pipeline latency (ms) polled via NvAPI_D3D_GetLatency, or -1.f if unavailable.
float GetReflexPipelineMs();

// Smoothed real game FPS measured at game Present().
float SmoothedBaseFps();
float SmoothedUncappedFps();
uint32_t ResetGeneration();
bool InWarmup();

// Clears any pending generated frame (e.g. when Apex is turned off or reset) and drains the pacer thread.
void Drain();

// Stops the pacer thread and releases GPU resources. When process_exiting is true, avoids blocking on loader lock.
void Shutdown(bool process_exiting);

// True while attached to a native swap chain.
bool Active();

// Returns the real DXGI swap chain's format (e.g. DXGI_FORMAT_R16G16B16A16_FLOAT).
DXGI_FORMAT SwapFormat();

}  // namespace hsf::apex_present
