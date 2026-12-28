#pragma once

#include <d3d12.h>
#include <windows.h>
#include <cstdint>

namespace hsf::apex_reflex {

// Matches NVIDIA NV_LATENCY_MARKER_TYPE.
enum class Marker : uint32_t {
  SimulationStart = 0,
  SimulationEnd = 1,
  RenderSubmitStart = 2,
  RenderSubmitEnd = 3,
  PresentStart = 4,
  PresentEnd = 5,
  InputSample = 6,
  TriggerFlash = 7,
  PcLatencyPing = 8,
  OutOfBandRenderSubmitStart = 9,
  OutOfBandRenderSubmitEnd = 10,
  OutOfBandPresentStart = 11,
  OutOfBandPresentEnd = 12,
};

// Initialize direct NVAPI Reflex/PCL + PCLStats ETW provider on the given D3D12 device (no Streamline required).
bool Init(ID3D12Device* device);
bool Ready();

// Start PCLStats ping thread & WH_GETMESSAGE listener on the game window so PresentMon/RTSS measures real PCL.
void StartPclPing(HWND hwnd);

// If a ping arrived BEFORE current frame's SimulationStart and was pumped during this frame, tag current frame_id now.
void FlushPendingPclPingForCurrentFrame(uint64_t frame_id);

// Emit PcLatencyPing marker on next_id for any ping that arrived after the previous frame's SimulationStart.
void FlushPendingPclPing(uint64_t frame_id);

// Configure Reflex low latency, boost, and optional real-frame FPS cap (0 = uncapped).
bool Configure(bool low_latency, bool boost, uint32_t base_fps_cap);

// Sleep the game CPU thread to keep the render queue empty and enforce base_fps_cap.
bool Sleep();

// Emit a Reflex / PCL latency marker (NVAPI + PCLStats ETW) for frame_id.
bool Mark(Marker marker, uint64_t frame_id);

struct LatencyBreakdown {
  float pipe_ms = -1.f;
  float sim_ms = -1.f;
  float gpu_ms = -1.f;
  float pres_ms = -1.f;
  float queue_ms = -1.f;
  uint32_t frames = 0;
};

// Poll NVAPI driver latency report (~2 Hz throttled). Returns true when a fresh median is available.
bool PollLatencyMs(float& out_pipeline_ms, float* out_work_ms = nullptr, LatencyBreakdown* out_breakdown = nullptr);

// Discard queued NVAPI latency reports up to the current frame (call on ResizeBuffers / big stalls).
void DiscardPendingReports();

// Next monotonic frame ID for markers.
uint64_t NextFrameId();
uint64_t CurrentFrameId();

void Shutdown();

}  // namespace hsf::apex_reflex
