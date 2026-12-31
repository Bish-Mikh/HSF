// Apex ANR FG's direct D3D12 provider. HSF owns the native FP16 swap chain and its paced presentation.
#pragma once

#include <d3d12.h>
#include <dxgi1_4.h>

#include <cstdint>
#include <memory>

namespace hsf::slbring {
struct FrameFeed;
}

namespace hsf::apex {

class Provider {
public:
  static constexpr uint32_t MAX_GENERATED = 5;  // up to 6x (5 generated + 1 real)

  Provider();
  ~Provider();
  bool Init(const wchar_t* path, ID3D12Device* device, bool debug);
  bool Ready() const;
  unsigned MaxGenerated() const;
  const char* LastError() const;

private:
  struct Api;
  std::unique_ptr<Api> api_;
  friend class Session;
};

enum class FrameResult { failed, real_only, generated };

struct RecordOutput {
  FrameResult result = FrameResult::failed;
  uint32_t slot = 0;
  uint32_t gen_count = 0;
  uint64_t eval_fence_value = 0;
};

struct HudInputs {
  ID3D12Resource* hudless = nullptr;
  ID3D12Resource* ui = nullptr;
  bool alpha_only = false;
  D3D12_RESOURCE_STATES hudless_state = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
  D3D12_RESOURCE_STATES ui_state = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
};

class Session {
public:
  static constexpr uint32_t RING_SLOTS = 4;

  Session();
  ~Session();
  bool Init(Provider& provider, const slbring::FrameFeed& feed, unsigned input_width, unsigned input_height);
  RecordOutput Record(ID3D12GraphicsCommandList* list, const slbring::FrameFeed& feed, ID3D12Resource* motion,
                      D3D12_RESOURCE_STATES motion_state, ID3D12Resource* depth, bool dilated, bool reset, unsigned frames = 1,
                      const HudInputs* hud = nullptr);
  // Records and immediately submits on the session queue using its internal eval command list (used at Present, after ReShade overlay).
  RecordOutput EvaluateAndSubmit(const slbring::FrameFeed& feed, ID3D12Resource* motion,
                                 D3D12_RESOURCE_STATES motion_state, ID3D12Resource* depth, bool dilated, bool reset, unsigned frames = 1,
                                 const HudInputs* hud = nullptr);

  // Thread-safe copy from ring slot (`which`: 0..gen_count-1 = generated frames, -1 = real original) into `target` (PRESENT state).
  // Executes on the session's D3D12 command queue and returns S_OK on submission.
  HRESULT CopyRingTo(uint32_t slot, int which, ID3D12Resource* target, ID3D12CommandQueue* copy_queue = nullptr);
  // Wait for all pending CopyRingTo submissions to finish on the GPU (used before ResizeBuffers / shutdown).
  void DrainCopies();
  // Wait for the previous frame's GPU evaluation (N-1) so GPU queue stays <= 1 frame without polluting RenderSubmit markers.
  void WaitPrevEval();
  // Pacer-thread wait for a specific eval_fence_value (interruptible by wake_event).
  bool WaitForEval(uint64_t eval_val, HANDLE wake_event);
  // Pacer-thread check (after WaitForEval) whether Apex requested bypassing generated frames (e.g. scene cut).
  bool ShouldBypassInterpolation(uint32_t slot) const;

  // Direct helpers for offline readback tests (operate on the most recently recorded slot).
  bool BeginPresent(ID3D12Resource* back);
  HRESULT CopySecondGenerated(IDXGISwapChain3* swap);
  HRESULT RestoreReal(IDXGISwapChain3* swap);
  void EndPresent();

private:
  struct State;
  std::unique_ptr<State> state_;
};

}  // namespace hsf::apex
