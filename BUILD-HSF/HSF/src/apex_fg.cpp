#include "apex_fg.h"

#include "hsf_log.h"
#include "sl_bring.h"

#include <nvsdk_ngx_params.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <cstdio>
#include <limits>
#include <map>
#include <mutex>
#include <string>
#include <type_traits>
#include <variant>

namespace hsf::apex {
namespace {

using Microsoft::WRL::ComPtr;
constexpr const char* LOG = "APEX";
constexpr D3D12_RESOURCE_STATES READ = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
constexpr D3D12_RESOURCE_STATES READ_ANY = READ | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
constexpr D3D12_RESOURCE_STATES UAV = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;

using InitFn = NVSDK_NGX_Result(NVSDK_CONV*)(unsigned long long, const wchar_t*, ID3D12Device*, NVSDK_NGX_Version, const NVSDK_NGX_FeatureCommonInfo*);
using PopulateFn = NVSDK_NGX_Result(NVSDK_CONV*)(NVSDK_NGX_Parameter*);
using CreateFn = NVSDK_NGX_Result(NVSDK_CONV*)(ID3D12GraphicsCommandList*, NVSDK_NGX_Feature, NVSDK_NGX_Parameter*, NVSDK_NGX_Handle**);
using EvaluateFn = NVSDK_NGX_Result(NVSDK_CONV*)(ID3D12GraphicsCommandList*, const NVSDK_NGX_Handle*, NVSDK_NGX_Parameter*, PFN_NVSDK_NGX_ProgressCallback);
using ReleaseFn = NVSDK_NGX_Result(NVSDK_CONV*)(NVSDK_NGX_Handle*);
using ShutdownFn = NVSDK_NGX_Result(NVSDK_CONV*)(ID3D12Device*);

// The provider ABI and resource keys are documented by Apex nr-replay (FG-V.B20)
// and NVIDIA's NVSDK_NGX_Parameter and DLSS-G headers, v310.9.16.
class Parameters final : public NVSDK_NGX_Parameter {
public:
  void Set(const char* name, unsigned long long value) override { Put(name, value); }
  void Set(const char* name, float value) override { Put(name, static_cast<double>(value)); }
  void Set(const char* name, double value) override { Put(name, value); }
  void Set(const char* name, unsigned value) override { Put(name, static_cast<unsigned long long>(value)); }
  void Set(const char* name, int value) override { Put(name, static_cast<double>(value)); }
  void Set(const char* name, ID3D11Resource* value) override { Put(name, value); }
  void Set(const char* name, ID3D12Resource* value) override { Put(name, value); }
  void Set(const char* name, void* value) override { Put(name, value); }

  NVSDK_NGX_Result Get(const char* name, unsigned long long* out) const override { return Number(name, out); }
  NVSDK_NGX_Result Get(const char* name, float* out) const override { return Number(name, out); }
  NVSDK_NGX_Result Get(const char* name, double* out) const override { return Number(name, out); }
  NVSDK_NGX_Result Get(const char* name, unsigned* out) const override { return Number(name, out); }
  NVSDK_NGX_Result Get(const char* name, int* out) const override { return Number(name, out); }
  NVSDK_NGX_Result Get(const char* name, ID3D11Resource** out) const override { return Pointer(name, out); }
  NVSDK_NGX_Result Get(const char* name, ID3D12Resource** out) const override { return Pointer(name, out); }
  NVSDK_NGX_Result Get(const char* name, void** out) const override { return Pointer(name, out); }
  void Reset() override { values_.clear(); }

private:
  using Value = std::variant<unsigned long long, double, ID3D11Resource*, ID3D12Resource*, void*>;
  std::map<std::string, Value, std::less<>> values_;

  void Put(const char* name, Value value) {
    const auto it = values_.lower_bound(name);
    if (it != values_.end() && it->first == name) it->second = value;
    else values_.emplace_hint(it, name, value);
  }

  template <typename T>
  NVSDK_NGX_Result Number(const char* name, T* out) const {
    const auto it = values_.find(name);
    if (it == values_.end() || out == nullptr) return NVSDK_NGX_Result_Fail;
    return std::visit([out](auto value) {
      using V = decltype(value);
      if constexpr (std::is_arithmetic_v<V>) {
        if constexpr (std::is_integral_v<T>) {
          if constexpr (std::is_floating_point_v<V>) {
            if (!(value >= static_cast<V>(std::numeric_limits<T>::lowest()) &&
                  value < static_cast<V>(std::numeric_limits<T>::max()) + 1.0)) return NVSDK_NGX_Result_Fail;
          } else if (value > static_cast<V>(std::numeric_limits<T>::max())) {
            return NVSDK_NGX_Result_Fail;
          }
        }
        *out = static_cast<T>(value);
        return NVSDK_NGX_Result_Success;
      } else {
        return NVSDK_NGX_Result_Fail;
      }
    }, it->second);
  }

  template <typename T>
  NVSDK_NGX_Result Pointer(const char* name, T** out) const {
    const auto it = values_.find(name);
    if (it == values_.end() || out == nullptr) return NVSDK_NGX_Result_Fail;
    return std::visit([out](auto value) {
      using V = decltype(value);
      if constexpr (std::is_same_v<V, T*> || std::is_same_v<V, void*> ||
                    (std::is_same_v<T, void> && std::is_pointer_v<V>)) {
        *out = static_cast<T*>(value);
        return NVSDK_NGX_Result_Success;
      } else {
        return NVSDK_NGX_Result_Fail;
      }
    }, it->second);
  }
};

template <typename Fn>
bool Resolve(HMODULE module, const char* name, Fn& fn) {
  fn = reinterpret_cast<Fn>(GetProcAddress(module, name));
  if (!fn) hsflog::Writef(LOG, "missing provider export %s", name);
  return fn != nullptr;
}

void Barrier(ID3D12GraphicsCommandList* list, ID3D12Resource* resource, D3D12_RESOURCE_STATES from, D3D12_RESOURCE_STATES to) {
  if (from == to) return;
  D3D12_RESOURCE_BARRIER barrier{};
  barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
  barrier.Transition = {resource, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, from, to};
  list->ResourceBarrier(1, &barrier);
}

}  // namespace

struct Provider::Api {
  HMODULE module = nullptr;
  ComPtr<ID3D12Device> device;
  PopulateFn populate = nullptr;
  CreateFn create = nullptr;
  EvaluateFn evaluate = nullptr;
  ReleaseFn release = nullptr;
  ShutdownFn shutdown = nullptr;
  bool debug = false;
  unsigned max_generated = 1;
  std::string last_error;

  ~Api() {
    if (device && shutdown) {
      const auto result = shutdown(device.Get());
      hsflog::Writef(LOG, "provider shutdown 0x%08x", static_cast<unsigned>(result));
    }
    if (module) FreeLibrary(module);
  }
};

Provider::Provider() = default;
Provider::~Provider() = default;

bool Provider::Init(const wchar_t* path, ID3D12Device* device, bool debug) {
  auto api = std::make_unique<Api>();
  hsflog::Writef(LOG, "loading provider %ls", path);
  api->module = LoadLibraryExW(path, nullptr, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
  if (!api->module) {
    const DWORD err = GetLastError();
    char msg[128];
    std::snprintf(msg, sizeof(msg), "could not load HSF_apex\\dlssg\\nvngx_dlssg.dll (Win32 %lu)", err);
    api->last_error = msg;
    hsflog::Writef(LOG, "provider or dependency could not load (Win32 %lu)", err);
    api_ = std::move(api);
    return false;
  }
  InitFn init = nullptr;
  FARPROC presentation = GetProcAddress(api->module, "NRFG_PresentationControl");
  if (!presentation) hsflog::Write(LOG, "missing Apex provider identifier NRFG_PresentationControl");
  const bool exports = Resolve(api->module, "NVSDK_NGX_D3D12_Init_Ext", init)
      & Resolve(api->module, "NVSDK_NGX_D3D12_PopulateParameters_Impl", api->populate)
      & Resolve(api->module, "NVSDK_NGX_D3D12_CreateFeature", api->create)
      & Resolve(api->module, "NVSDK_NGX_D3D12_EvaluateFeature", api->evaluate)
      & Resolve(api->module, "NVSDK_NGX_D3D12_ReleaseFeature", api->release)
      & Resolve(api->module, "NVSDK_NGX_D3D12_Shutdown1", api->shutdown);
  if (!exports || !presentation) {
    api->last_error = "missing Apex NGX exports in nvngx_dlssg.dll";
    api_ = std::move(api);
    return false;
  }
  const std::wstring dll_path(path);
  const std::wstring folder = dll_path.substr(0, dll_path.find_last_of(L"\\/"));
  const auto result = init(1, folder.c_str(), device, NVSDK_NGX_Version_API, nullptr);
  hsflog::Writef(LOG, "D3D12 provider init 0x%08x", static_cast<unsigned>(result));
  if (NVSDK_NGX_FAILED(result)) {
    char msg[96];
    std::snprintf(msg, sizeof(msg), "Apex D3D12 init failed (0x%08x)", static_cast<unsigned>(result));
    api->last_error = msg;
    api_ = std::move(api);
    return false;
  }
  api->device = device;
  api->debug = debug;
  Parameters parameters;
  unsigned capacity = 1;
  if (!NVSDK_NGX_FAILED(api->populate(&parameters))) parameters.Get("DLSSG.MultiFrameCountMax", &capacity);
  api->max_generated = std::clamp(capacity, 1u, MAX_GENERATED);
  hsflog::Writef(LOG, "provider reports %u generated frames; HSF supports up to %u (2x-%ux)", capacity, api->max_generated, api->max_generated + 1);
  api_ = std::move(api);
  return true;
}

bool Provider::Ready() const { return api_ && api_->device != nullptr; }
unsigned Provider::MaxGenerated() const { return api_ && api_->device ? api_->max_generated : 0u; }
const char* Provider::LastError() const { return api_ ? api_->last_error.c_str() : ""; }

struct Session::State {
  Provider::Api* api = nullptr;
  ComPtr<ID3D12CommandQueue> queue;
  Parameters parameters;
  NVSDK_NGX_Handle* feature = nullptr;
  struct RingEntry {
    ComPtr<ID3D12Resource> original;
    std::array<ComPtr<ID3D12Resource>, Provider::MAX_GENERATED> interpolated;
    ComPtr<ID3D12Resource> disable_interp;
    UINT64 copy_busy_until = 0;
  };
  std::array<RingEntry, RING_SLOTS> ring;
  ComPtr<ID3D12Resource> provider_real;
  ComPtr<ID3D12Resource> bypass_zero;
  ComPtr<ID3D12Resource> bypass_readback;
  const uint32_t* bypass_mapped = nullptr;
  unsigned width = 0, height = 0, motion_width = 0, motion_height = 0;
  bool failed = false;
  unsigned submitted = 0, last_frames = 0;
  uint32_t last_slot = 0;

  std::mutex copy_mutex;
  struct CopySlot {
    ComPtr<ID3D12CommandAllocator> allocator;
    UINT64 busy_until = 0;
  };
  std::array<CopySlot, 12> copy_slots;
  ComPtr<ID3D12GraphicsCommandList> copy_list;
  std::array<CopySlot, 4> eval_slots;
  ComPtr<ID3D12GraphicsCommandList> eval_list;
  ComPtr<ID3D12Fence> eval_fence;
  HANDLE eval_event = nullptr;
  HANDLE pacer_eval_event = nullptr;
  UINT64 eval_fence_value = 0;
  size_t eval_slot = 0;
  ComPtr<ID3D12Fence> fence;
  HANDLE fence_event = nullptr;
  UINT64 fence_value = 0;
  size_t copy_slot = 0;
  ~State() {
    Drain();
    if (eval_fence && eval_fence_value && eval_fence->GetCompletedValue() < eval_fence_value) {
      if (eval_event && SUCCEEDED(eval_fence->SetEventOnCompletion(eval_fence_value, eval_event)))
        WaitForSingleObject(eval_event, 2000);
    }
    if (eval_event) CloseHandle(eval_event);
    if (pacer_eval_event) CloseHandle(pacer_eval_event);
    if (fence_event) CloseHandle(fence_event);
    if (bypass_readback && bypass_mapped) {
      bypass_readback->Unmap(0, nullptr);
      bypass_mapped = nullptr;
    }
    if (feature && api && api->release) api->release(feature);
  }

  void Drain() {
    std::lock_guard<std::mutex> lock(copy_mutex);
    if (fence && fence_value && fence->GetCompletedValue() < fence_value) {
      const bool done = fence_event && SUCCEEDED(fence->SetEventOnCompletion(fence_value, fence_event)) &&
                        WaitForSingleObject(fence_event, 2000) == WAIT_OBJECT_0;
      if (!done && api && api->device)
        hsflog::Writef(LOG, "presentation fence timeout on drain, device 0x%08lx", api->device->GetDeviceRemovedReason());
    }
  }

  HRESULT SubmitCopy(ID3D12Resource* target, ID3D12Resource* source, D3D12_RESOURCE_STATES source_state, ID3D12CommandQueue* exec_queue = nullptr, UINT64* out_fence_val = nullptr) {
    if (!target || !source || failed) return E_FAIL;
    std::lock_guard<std::mutex> lock(copy_mutex);
    auto& slot = copy_slots[copy_slot];
    const UINT64 completed = fence->GetCompletedValue();
    if (completed == UINT64_MAX) {
      failed = true;
      return DXGI_ERROR_DEVICE_REMOVED;
    }
    if (completed < slot.busy_until) {
      if (fence_event && SUCCEEDED(fence->SetEventOnCompletion(slot.busy_until, fence_event)))
        WaitForSingleObject(fence_event, 200);
      if (fence->GetCompletedValue() < slot.busy_until) return E_PENDING;
    }
    HRESULT hr = slot.allocator->Reset();
    if (FAILED(hr)) return hr;
    hr = copy_list->Reset(slot.allocator.Get(), nullptr);
    if (FAILED(hr)) return hr;
    auto* list = copy_list.Get();
    Barrier(list, target, D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_COPY_DEST);
    Barrier(list, source, source_state, D3D12_RESOURCE_STATE_COPY_SOURCE);
    list->CopyResource(target, source);
    Barrier(list, source, D3D12_RESOURCE_STATE_COPY_SOURCE, source_state);
    Barrier(list, target, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PRESENT);
    hr = list->Close();
    if (FAILED(hr)) return hr;
    ID3D12CommandQueue* const q = exec_queue ? exec_queue : queue.Get();
    ID3D12CommandList* const commands[] = {list};
    q->ExecuteCommandLists(1, commands);
    const UINT64 next = fence_value + 1;
    hr = q->Signal(fence.Get(), next);
    if (SUCCEEDED(hr)) {
      fence_value = next;
      slot.busy_until = next;
      if (out_fence_val) *out_fence_val = next;
      copy_slot = (copy_slot + 1) % copy_slots.size();
    }
    return hr;
  }
};

Session::Session() = default;
Session::~Session() = default;

bool Session::Init(Provider& provider, const slbring::FrameFeed& feed, unsigned input_width, unsigned input_height) {
  if (!provider.Ready() || !feed.device || !feed.queue || !feed.back_buffer) return false;
  auto state = std::make_unique<State>();
  state->api = provider.api_.get();
  state->queue = feed.queue;
  auto desc = feed.back_buffer->GetDesc();
  state->width = static_cast<unsigned>(desc.Width);
  state->height = desc.Height;
  state->motion_width = input_width;
  state->motion_height = input_height;
  desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
  desc.Alignment = 0;
  const D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_DEFAULT};
  HRESULT hr = S_OK;
  for (auto& entry : state->ring) {
    desc.Flags = D3D12_RESOURCE_FLAG_NONE;
    if (SUCCEEDED(hr)) hr = feed.device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, READ, nullptr, IID_PPV_ARGS(&entry.original));
    desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    if (SUCCEEDED(hr)) hr = feed.device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, UAV, nullptr, IID_PPV_ARGS(&entry.interpolated[0]));
  }
  desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
  if (SUCCEEDED(hr)) hr = feed.device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, UAV, nullptr, IID_PPV_ARGS(&state->provider_real));
  D3D12_RESOURCE_DESC buf_desc{};
  buf_desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
  buf_desc.Width = 256;
  buf_desc.Height = 1;
  buf_desc.DepthOrArraySize = 1;
  buf_desc.MipLevels = 1;
  buf_desc.Format = DXGI_FORMAT_UNKNOWN;
  buf_desc.SampleDesc.Count = 1;
  buf_desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
  buf_desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
  for (auto& entry : state->ring) {
    if (SUCCEEDED(hr)) hr = feed.device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &buf_desc, UAV, nullptr, IID_PPV_ARGS(&entry.disable_interp));
  }
  buf_desc.Flags = D3D12_RESOURCE_FLAG_NONE;
  const D3D12_HEAP_PROPERTIES upload_heap{D3D12_HEAP_TYPE_UPLOAD};
  if (SUCCEEDED(hr)) hr = feed.device->CreateCommittedResource(&upload_heap, D3D12_HEAP_FLAG_NONE, &buf_desc, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&state->bypass_zero));
  if (SUCCEEDED(hr) && state->bypass_zero) {
    void* mapped_z = nullptr;
    if (SUCCEEDED(state->bypass_zero->Map(0, nullptr, &mapped_z)) && mapped_z) {
      std::memset(mapped_z, 0, 256);
      state->bypass_zero->Unmap(0, nullptr);
    }
  }
  buf_desc.Width = static_cast<UINT64>(RING_SLOTS) * 256u;
  const D3D12_HEAP_PROPERTIES readback_heap{D3D12_HEAP_TYPE_READBACK};
  if (SUCCEEDED(hr)) hr = feed.device->CreateCommittedResource(&readback_heap, D3D12_HEAP_FLAG_NONE, &buf_desc, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&state->bypass_readback));
  if (SUCCEEDED(hr) && state->bypass_readback) {
    void* mapped_rb = nullptr;
    if (SUCCEEDED(state->bypass_readback->Map(0, nullptr, &mapped_rb)) && mapped_rb) {
      state->bypass_mapped = static_cast<const uint32_t*>(mapped_rb);
    }
  }
  for (auto& slot : state->copy_slots) {
    if (SUCCEEDED(hr)) hr = feed.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&slot.allocator));
  }
  if (SUCCEEDED(hr)) hr = feed.device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, state->copy_slots[0].allocator.Get(), nullptr, IID_PPV_ARGS(&state->copy_list));
  if (SUCCEEDED(hr)) hr = state->copy_list->Close();
  if (SUCCEEDED(hr)) hr = feed.device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&state->fence));
  if (SUCCEEDED(hr)) {
    state->fence_event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!state->fence_event) hr = HRESULT_FROM_WIN32(GetLastError());
  }
  for (auto& es : state->eval_slots) {
    if (SUCCEEDED(hr)) hr = feed.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&es.allocator));
  }
  if (SUCCEEDED(hr)) hr = feed.device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, state->eval_slots[0].allocator.Get(), nullptr, IID_PPV_ARGS(&state->eval_list));
  if (SUCCEEDED(hr)) hr = state->eval_list->Close();
  if (SUCCEEDED(hr)) hr = feed.device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&state->eval_fence));
  if (SUCCEEDED(hr)) {
    state->eval_event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    state->pacer_eval_event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!state->eval_event || !state->pacer_eval_event) hr = HRESULT_FROM_WIN32(GetLastError());
  }
  if (FAILED(hr)) {
    hsflog::Writef(LOG, "FP16 resources or presentation queue setup failed (0x%08lx)", hr);
    return false;
  }
  auto& p = state->parameters;
  const auto populated = state->api->populate(&p);
  if (NVSDK_NGX_FAILED(populated)) {
    hsflog::Writef(LOG, "provider parameters failed (0x%08x)", static_cast<unsigned>(populated));
    return false;
  }
  p.Set("CreationNodeMask", 1u);
  p.Set("VisibilityNodeMask", 1u);
  p.Set(NVSDK_NGX_Parameter_Width, state->width);
  p.Set(NVSDK_NGX_Parameter_Height, state->height);
  p.Set("DLSSG.Width", state->width);
  p.Set("DLSSG.Height", state->height);
  p.Set("DLSSG.BackbufferFormat", static_cast<unsigned>(desc.Format));
  p.Set("DLSSG.InternalWidth", input_width);
  p.Set("DLSSG.InternalHeight", input_height);
  p.Set("DLSSG.DynamicResolution", 1u);
  state_ = std::move(state);
  return true;
}

RecordOutput Session::Record(ID3D12GraphicsCommandList* list, const slbring::FrameFeed& feed, ID3D12Resource* motion,
                             D3D12_RESOURCE_STATES motion_state, ID3D12Resource* depth, bool dilated, bool reset, unsigned frames,
                             const HudInputs* hud) {
  RecordOutput out{};
  if (!state_) return out;
  auto& s = *state_;
  if (s.failed) return out;
  frames = std::clamp(frames, 1u, s.api->max_generated);
  for (unsigned k = 1; k < frames; ++k) {
    for (auto& entry : s.ring) {
      if (!entry.interpolated[k]) {
        const auto desc = entry.interpolated[0]->GetDesc();
        const D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_DEFAULT};
        const HRESULT hr = s.api->device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, UAV, nullptr,
                                                                  IID_PPV_ARGS(&entry.interpolated[k]));
        if (FAILED(hr)) {
          hsflog::Writef(LOG, "interpolated FP16 resource %u failed 0x%08lx", k + 1, hr);
          s.failed = true;
          return out;
        }
      }
    }
  }
  const uint32_t slot = s.submitted % RING_SLOTS;
  auto& entry = s.ring[slot];
  reset |= s.last_frames != frames;
  s.last_frames = frames;
  auto& p = s.parameters;
  const DXGI_FORMAT bb_fmt = entry.original->GetDesc().Format;
  const bool is_hdr = bb_fmt == DXGI_FORMAT_R16G16B16A16_FLOAT || bb_fmt == DXGI_FORMAT_R16G16B16A16_TYPELESS ||
                      bb_fmt == DXGI_FORMAT_R10G10B10A2_UNORM || bb_fmt == DXGI_FORMAT_R10G10B10A2_TYPELESS ||
                      feed.colour_space == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020 ||
                      feed.colour_space == DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709;
  p.Set("DLSSG.ColorBuffersHDR", is_hdr ? 1u : 0u);
  if (!s.feature) {
    const auto created = s.api->create(list, NVSDK_NGX_Feature_FrameGeneration, &p, &s.feature);
    hsflog::Writef(LOG, "CreateFeature 0x%08x, colour in/out format %u, %ux%u, scRGB %u, HDR conversion off, motion %u and depth %u at %ux%u",
                   static_cast<unsigned>(created), static_cast<unsigned>(entry.original->GetDesc().Format), s.width, s.height,
                   feed.colour_space, static_cast<unsigned>(motion->GetDesc().Format), static_cast<unsigned>(depth->GetDesc().Format), s.motion_width, s.motion_height);
    if (!s.feature || NVSDK_NGX_FAILED(created)) {
      s.failed = true;
      return out;
    }
    reset = true;
  }
  const auto source_state = static_cast<D3D12_RESOURCE_STATES>(feed.back_buffer_state);
  Barrier(list, feed.back_buffer, source_state, D3D12_RESOURCE_STATE_COPY_SOURCE);
  Barrier(list, entry.original.Get(), READ, D3D12_RESOURCE_STATE_COPY_DEST);
  list->CopyResource(entry.original.Get(), feed.back_buffer);
  Barrier(list, entry.original.Get(), D3D12_RESOURCE_STATE_COPY_DEST, READ);
  Barrier(list, feed.back_buffer, D3D12_RESOURCE_STATE_COPY_SOURCE, source_state);
  p.Set("DLSSG.Backbuffer", entry.original.Get());
  p.Set("DLSSG.MVecs", motion);
  p.Set("DLSSG.Depth", depth);
  p.Set("DLSSG.OutputReal", s.provider_real.Get());
  const bool use_hudless = hud && hud->hudless != nullptr;
  const bool use_ui = use_hudless && hud->ui != nullptr;
  if (use_hudless) {
    p.Set("DLSSG.HUDLess", hud->hudless);
    if (use_ui) {
      if (hud->alpha_only) {
        p.Set("DLSSG.UIAlpha", hud->ui);
        p.Set("DLSSG.UI", static_cast<ID3D12Resource*>(nullptr));
      } else {
        p.Set("DLSSG.UI", hud->ui);
        p.Set("DLSSG.UIAlpha", static_cast<ID3D12Resource*>(nullptr));
      }
    } else {
      p.Set("DLSSG.UI", static_cast<ID3D12Resource*>(nullptr));
      p.Set("DLSSG.UIAlpha", static_cast<ID3D12Resource*>(nullptr));
    }
  } else {
    p.Set("DLSSG.HUDLess", static_cast<ID3D12Resource*>(nullptr));
    p.Set("DLSSG.UI", static_cast<ID3D12Resource*>(nullptr));
    p.Set("DLSSG.UIAlpha", static_cast<ID3D12Resource*>(nullptr));
  }
  p.Set("DLSSG.Reset", reset ? 1u : 0u);
  p.Set("DLSSG.BackbufferFrameID", s.submitted + 1);
  p.Set("DLSSG.MultiFrameCount", frames);
  p.Set("DLSSG.DepthInverted", static_cast<unsigned>(feed.depth_inverted));
  p.Set("DLSSG.CameraMotionIncluded", 1u);
  p.Set("DLSSG.MvecDilated", static_cast<unsigned>(dilated));
  p.Set("DLSSG.MvecJittered", static_cast<unsigned>(feed.jittered));
  p.Set("DLSSG.JitterOffsetX", feed.jitter[0]);
  p.Set("DLSSG.JitterOffsetY", feed.jitter[1]);
  const unsigned render_width = feed.width ? feed.width : s.motion_width;
  const unsigned render_height = feed.height ? feed.height : s.motion_height;
  // HSF's shared inputs express motion in UV units. Apex's direct provider expects pixels in the motion subrect.
  const float motion_scale_x = feed.scale[0] * static_cast<float>(render_width);
  const float motion_scale_y = feed.scale[1] * static_cast<float>(render_height);
  p.Set("DLSSG.MvecScaleX", motion_scale_x);
  p.Set("DLSSG.MvecScaleY", motion_scale_y);
  if (s.api->debug && s.submitted == 0)
    hsflog::Writef(LOG, "motion scale UV %.6g %.6g, Apex pixels %.6g %.6g", feed.scale[0], feed.scale[1], motion_scale_x, motion_scale_y);
  p.Set("DLSSG.MVecsSubrectBaseX", feed.x);
  p.Set("DLSSG.MVecsSubrectBaseY", feed.y);
  p.Set("DLSSG.MVecsSubrectWidth", render_width);
  p.Set("DLSSG.MVecsSubrectHeight", render_height);
  p.Set("DLSSG.DepthSubrectBaseX", feed.x);
  p.Set("DLSSG.DepthSubrectBaseY", feed.y);
  p.Set("DLSSG.DepthSubrectWidth", render_width);
  p.Set("DLSSG.DepthSubrectHeight", render_height);
  Barrier(list, motion, motion_state, READ);
  Barrier(list, depth, READ_ANY, READ);
  if (use_hudless) Barrier(list, hud->hudless, hud->hudless_state, READ);
  if (use_ui) Barrier(list, hud->ui, hud->ui_state, READ);
  if (entry.disable_interp && s.bypass_zero) {
    Barrier(list, entry.disable_interp.Get(), UAV, D3D12_RESOURCE_STATE_COPY_DEST);
    list->CopyBufferRegion(entry.disable_interp.Get(), 0, s.bypass_zero.Get(), 0, 4);
    Barrier(list, entry.disable_interp.Get(), D3D12_RESOURCE_STATE_COPY_DEST, UAV);
    p.Set("DLSSG.OutputDisableInterpolation", entry.disable_interp.Get());
  }
  NVSDK_NGX_Result evaluated = NVSDK_NGX_Result_Success;
  for (unsigned index = 1; index <= frames; ++index) {
    p.Set("DLSSG.MultiFrameIndex", index);
    p.Set("DLSSG.OutputInterpolated", entry.interpolated[index - 1].Get());
    evaluated = s.api->evaluate(list, s.feature, &p, nullptr);
    if (NVSDK_NGX_FAILED(evaluated)) break;
  }
  if (entry.disable_interp && s.bypass_readback) {
    Barrier(list, entry.disable_interp.Get(), UAV, D3D12_RESOURCE_STATE_COPY_SOURCE);
    list->CopyBufferRegion(s.bypass_readback.Get(), static_cast<UINT64>(slot) * 256u, entry.disable_interp.Get(), 0, 4);
    Barrier(list, entry.disable_interp.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, UAV);
  }
  if (use_ui) Barrier(list, hud->ui, READ, hud->ui_state);
  if (use_hudless) Barrier(list, hud->hudless, READ, hud->hudless_state);
  Barrier(list, depth, READ, READ_ANY);
  Barrier(list, motion, READ, motion_state);
  s.last_slot = slot;
  const unsigned submitted = ++s.submitted;
  if (NVSDK_NGX_FAILED(evaluated) || submitted == 1 || (s.api->debug && (reset || submitted % 120 == 0))) {
    hsflog::Writef(LOG, "EvaluateFeature frame %u (slot %u, %ux) 0x%08x, reset %u",
                   submitted, slot, frames + 1, static_cast<unsigned>(evaluated), static_cast<unsigned>(reset));
  }
  if (NVSDK_NGX_FAILED(evaluated)) {
    s.failed = true;
    return out;
  }
  out.result = reset ? FrameResult::real_only : FrameResult::generated;
  out.slot = slot;
  out.gen_count = reset ? 0u : frames;
  return out;
}

RecordOutput Session::EvaluateAndSubmit(const slbring::FrameFeed& feed, ID3D12Resource* motion,
                                         D3D12_RESOURCE_STATES motion_state, ID3D12Resource* depth, bool dilated, bool reset, unsigned frames,
                                         const HudInputs* hud) {
  RecordOutput out{};
  if (!state_ || state_->failed || !state_->eval_list || !state_->eval_fence) return out;
  auto& s = *state_;
  auto& slot = s.eval_slots[s.eval_slot];
  const UINT64 completed = s.eval_fence->GetCompletedValue();
  if (completed == UINT64_MAX) {
    s.failed = true;
    return out;
  }
  if (completed < slot.busy_until) {
    if (s.eval_event && SUCCEEDED(s.eval_fence->SetEventOnCompletion(slot.busy_until, s.eval_event)))
      WaitForSingleObject(s.eval_event, 200);
    if (s.eval_fence->GetCompletedValue() < slot.busy_until) return out;
  }
  if (FAILED(slot.allocator->Reset()) || FAILED(s.eval_list->Reset(slot.allocator.Get(), nullptr))) return out;
  out = Record(s.eval_list.Get(), feed, motion, motion_state, depth, dilated, reset, frames, hud);
  if (FAILED(s.eval_list->Close())) {
    out.result = FrameResult::failed;
    return out;
  }
  UINT64 copy_busy = 0;
  {
    std::lock_guard<std::mutex> lock(s.copy_mutex);
    if (out.slot < RING_SLOTS) copy_busy = s.ring[out.slot].copy_busy_until;
  }
  if (copy_busy > 0 && s.fence && s.fence->GetCompletedValue() < copy_busy) {
    s.queue->Wait(s.fence.Get(), copy_busy);
  }
  ID3D12CommandList* const lists[] = {s.eval_list.Get()};
  s.queue->ExecuteCommandLists(1, lists);
  const UINT64 next = s.eval_fence_value + 1;
  if (SUCCEEDED(s.queue->Signal(s.eval_fence.Get(), next))) {
    s.eval_fence_value = next;
    slot.busy_until = next;
    s.eval_slot = (s.eval_slot + 1) % s.eval_slots.size();
    out.eval_fence_value = next;
  }
  return out;
}

void Session::WaitPrevEval() {
  if (!state_ || state_->failed || !state_->eval_fence) return;
  auto& s = *state_;
  if (s.eval_fence_value <= 1) return;
  const UINT64 prev_eval = s.eval_fence_value - 1;
  if (s.eval_fence->GetCompletedValue() < prev_eval) {
    if (s.eval_event && SUCCEEDED(s.eval_fence->SetEventOnCompletion(prev_eval, s.eval_event))) {
      WaitForSingleObject(s.eval_event, 50);
    }
  }
}

bool Session::WaitForEval(uint64_t eval_val, HANDLE wake_event) {
  if (!state_ || state_->failed || !state_->eval_fence || eval_val == 0) return true;
  auto& s = *state_;
  if (s.eval_fence->GetCompletedValue() >= eval_val) return true;
  if (!s.pacer_eval_event) return true;
  if (FAILED(s.eval_fence->SetEventOnCompletion(eval_val, s.pacer_eval_event))) return true;
  if (wake_event) {
    HANDLE handles[2] = {s.pacer_eval_event, wake_event};
    const DWORD w = WaitForMultipleObjects(2, handles, FALSE, 250);
    return w == WAIT_OBJECT_0 || s.eval_fence->GetCompletedValue() >= eval_val;
  }
  WaitForSingleObject(s.pacer_eval_event, 250);
  return s.eval_fence->GetCompletedValue() >= eval_val;
}

bool Session::ShouldBypassInterpolation(uint32_t slot) const {
  if (!state_ || !state_->bypass_mapped || slot >= RING_SLOTS) return false;
  return state_->bypass_mapped[(static_cast<size_t>(slot) * 256u) / sizeof(uint32_t)] != 0u;
}

HRESULT Session::CopyRingTo(uint32_t slot, int which, ID3D12Resource* target, ID3D12CommandQueue* copy_queue) {
  if (!state_ || slot >= RING_SLOTS || !target) return E_INVALIDARG;
  auto& entry = state_->ring[slot];
  ID3D12Resource* src = nullptr;
  D3D12_RESOURCE_STATES src_state = READ;
  if (which >= 0 && static_cast<uint32_t>(which) < Provider::MAX_GENERATED) {
    src = entry.interpolated[static_cast<size_t>(which)].Get();
    src_state = UAV;
  } else {
    src = entry.original.Get();
    src_state = READ;
  }
  return state_->SubmitCopy(target, src, src_state, copy_queue, &entry.copy_busy_until);
}

void Session::DrainCopies() {
  if (state_) state_->Drain();
}

bool Session::BeginPresent(ID3D12Resource* back) {
  if (!state_ || state_->failed) return false;
  return SUCCEEDED(CopyRingTo(state_->last_slot, 0, back));
}

HRESULT Session::CopySecondGenerated(IDXGISwapChain3* swap) {
  if (!state_ || !swap) return E_INVALIDARG;
  ComPtr<ID3D12Resource> back;
  HRESULT hr = swap->GetBuffer(swap->GetCurrentBackBufferIndex(), IID_PPV_ARGS(&back));
  return FAILED(hr) ? hr : CopyRingTo(state_->last_slot, 1, back.Get());
}

HRESULT Session::RestoreReal(IDXGISwapChain3* swap) {
  if (!state_ || !swap) return E_INVALIDARG;
  ComPtr<ID3D12Resource> back;
  HRESULT hr = swap->GetBuffer(swap->GetCurrentBackBufferIndex(), IID_PPV_ARGS(&back));
  return FAILED(hr) ? hr : CopyRingTo(state_->last_slot, -1, back.Get());
}

void Session::EndPresent() {
  // SubmitCopy already signals and advances the copy slot fence.
}

}  // namespace hsf::apex
