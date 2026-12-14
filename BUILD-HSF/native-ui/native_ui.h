#pragma once

#include <d3d12.h>
#include <wrl/client.h>

#include <array>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <unordered_map>

#include "fg_ui_image.h"

namespace hsf::native_ui {
using Microsoft::WRL::ComPtr;
using MapTexture = uint32_t (*)(void*, ID3D12Resource*, uint64_t*, int);
using MapSurface = int (*)(void*, ID3D12Resource*, uint8_t*);
using Launch = int (*)(void*, const void*, uint32_t);
using Note = void (*)(const char*);

constexpr uint32_t Tile = 48;
constexpr uint32_t Slots = 4;
constexpr uint32_t MinWidth = 640, MinHeight = 360;
constexpr uint32_t MaxWidth = 7680, MaxHeight = 4320;
enum Stage { Prep, Fused, Pull, Push };
enum Shader { History, Guide, Track, Apply, Snapshot, ShaderCount };

template<class T> T Get(const void* bytes, unsigned offset) {
  T result;
  std::memcpy(&result, static_cast<const uint8_t*>(bytes) + offset, sizeof(T));
  return result;
}

template<class T> void Put(void* bytes, unsigned offset, const T& value) {
  std::memcpy(static_cast<uint8_t*>(bytes) + offset, &value, sizeof(T));
}

struct Texture {
  uint32_t width = 0, height = 0;
  DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
  bool operator==(const Texture&) const = default;
};

struct HistoryArgs {
  uint64_t source, color;
  uint32_t W, H;
};

struct GuideArgs {
  uint64_t aux, guide0, guide1, output;
  uint32_t W, H, QW, QH, guide_w;
};

struct MotionArgs {
  uint64_t c0, c1, c2, h0, h1, h2, tracks;
  uint32_t W, H, QW, QH, tiles_x, tiles_y;
};

struct OutputArgs {
  MotionArgs values;
  uint64_t surface;
  uint64_t scratch;
  float phase;
  uint32_t motion;
};

static_assert(sizeof(HistoryArgs) == 24 && sizeof(GuideArgs) == 56 &&
              sizeof(MotionArgs) == 80 && sizeof(OutputArgs) == 104);

struct Record { Stage stage; void* context; };

struct Pipeline {
  std::unordered_map<uint64_t, Record> kernels;
  std::unordered_map<uint64_t, Texture> read, write;
  std::array<uint64_t, ShaderCount> shaders{};
  std::array<bool, Slots> valid{};
  ComPtr<ID3D12Device> device;
  ComPtr<ID3D12Resource> workspace;
  uint64_t workspace_bytes = 0;
  void* context = nullptr;
  void* current_list = nullptr;
  DWORD thread = 0;
  uint64_t serial = 0;
  float phase = -1.0f;
  uint32_t width = 0, height = 0;
  uint32_t qw = 0, qh = 0;
  uint32_t tiles_x = 0, tiles_y = 0;
  bool failed = false;
  bool check_device = true;
  unsigned applied = 0;

  uint32_t Pixels() const { return width * height; }
  uint32_t CueBytes() const { return qw * qh; }
  uint32_t Tiles() const { return tiles_x * tiles_y; }
  uint64_t ColorBytes() const { return static_cast<uint64_t>(Pixels()) * 4; }
  uint64_t ScratchOffset() const {
    return ((Slots * (ColorBytes() + CueBytes()) + static_cast<uint64_t>(Tiles()) * 8) + 255ull) & ~255ull;
  }
  uint64_t RequiredBytes() const {
    return ScratchOffset() + ColorBytes();
  }
  uint64_t Scratch() const {
    return workspace->GetGPUVirtualAddress() + ScratchOffset();
  }

  uint64_t Color(uint64_t n) const {
    return workspace->GetGPUVirtualAddress() + (n % Slots) * ColorBytes();
  }
  uint64_t Cue(uint64_t n) const {
    return workspace->GetGPUVirtualAddress() + Slots * ColorBytes() + (n % Slots) * CueBytes();
  }
  MotionArgs Sources() const {
    return {Color(serial - 2), Color(serial - 1), Color(serial),
            Cue(serial - 2), Cue(serial - 1), Cue(serial),
            workspace->GetGPUVirtualAddress() + Slots * (ColorBytes() + CueBytes()),
            width, height, qw, qh, tiles_x, tiles_y};
  }

  void ConfigureSize(uint32_t w, uint32_t h) {
    if (width == w && height == h) return;
    width = w;
    height = h;
    qw = (w + 3) / 4;
    qh = (h + 3) / 4;
    tiles_x = (w + Tile - 1) / Tile;
    tiles_y = (h + Tile - 1) / Tile;
    ResetHistory();
  }

  void ResetHistory() {
    valid = {};
    serial = 0;
    current_list = nullptr;
    phase = -1.0f;
    thread = 0;
  }
};

inline std::recursive_mutex guard;
inline std::array<Pipeline, 2> states;
inline std::array<MapTexture, 2> map_texture{};
inline std::array<MapSurface, 2> map_surface{};
inline std::array<std::atomic<bool>, 2> enabled{};

inline bool IsSupportedColor(const Texture& t) {
  return t.format == DXGI_FORMAT_R10G10B10A2_UNORM &&
         t.width >= MinWidth && t.width <= MaxWidth &&
         t.height >= MinHeight && t.height <= MaxHeight &&
         (t.width % 8) == 0 && (t.height % 2) == 0;
}

inline bool IsSupportedCue(const Texture& t) {
  return t.format == DXGI_FORMAT_R16G16_FLOAT &&
         t.width >= MinWidth / 4 && t.width <= (MaxWidth + 3) / 4 &&
         t.height >= MinHeight / 4 && t.height <= (MaxHeight + 3) / 4;
}

inline void Remember(std::unordered_map<uint64_t, Texture>& map, uint64_t handle, ID3D12Resource* source) {
  if (!source || !handle) return;
  const auto d = source->GetDesc();
  const Texture texture{static_cast<uint32_t>(d.Width), d.Height, d.Format};
  if (d.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D &&
      (IsSupportedColor(texture) || IsSupportedCue(texture))) {
    if (map.size() < 256 || map.contains(handle)) map.insert_or_assign(handle, texture);
  } else {
    map.erase(handle);
  }
}

template<size_t slot> uint32_t ReadTexture(void* context, ID3D12Resource* resource, uint64_t* view, int type) {
  const auto result = map_texture[slot](context, resource, view, type);
  if (result == 0 && view && enabled[slot]) {
    const std::lock_guard lock(guard);
    Remember(states[slot].read, *view, resource);
  }
  return result;
}

template<size_t slot> int WriteTexture(void* context, ID3D12Resource* resource, uint8_t* view) {
  const auto result = map_surface[slot](context, resource, view);
  if (result == 0 && view && enabled[slot]) {
    const std::lock_guard lock(guard);
    Remember(states[slot].write, Get<uint64_t>(view, 16), resource);
  }
  return result;
}

template<size_t slot, class Hooks>
void Attach(HMODULE module, Hooks& hooks, Note log) {
  const auto base = reinterpret_cast<uint8_t*>(module);
  auto* read = base + 0x31ae0;
  auto* write = base + 0x30d20;
  constexpr uint8_t surface_entry[]{0x48, 0x89, 0x5c, 0x24, 0x20, 0x55, 0x56, 0x57};
  if (std::memcmp(write, surface_entry, sizeof(surface_entry))) {
    if (log) {
      char line[160]{};
      std::snprintf(line, sizeof(line), "Native UI: surface entry does not match (%02x %02x %02x %02x %02x %02x).",
                    write[0], write[1], write[2], write[3], write[4], write[5]);
      log(line);
    }
    return;
  }
  const bool rd = hooks.Add("Native UI texture views", read, reinterpret_cast<void*>(&ReadTexture<slot>),
                            reinterpret_cast<void**>(&map_texture[slot]), log);
  const bool wr = rd && hooks.Add("Native UI output views", write, reinterpret_cast<void*>(&WriteTexture<slot>),
                                  reinterpret_cast<void**>(&map_surface[slot]), log);
  enabled[slot] = rd && wr;
}

template<size_t slot, class Create, class Chain>
void OnCreate(void* context, const char* name, uint64_t stock, uint32_t flags, Create create, Chain chain, Note log) {
  if (!enabled[slot] || !stock || !name) return;
  const std::lock_guard lock(guard);
  auto& s = states[slot];
  s.kernels.erase(stock);
  Stage stage;
  if (!std::strcmp(name, "Kernel_DownsampleRGBAndEstimateUIFused")) stage = Prep;
  else if (!std::strcmp(name, "Kernel_BlendCandidatesFused")) stage = Fused;
  else if (!std::strcmp(name, "Kernel_OutputPull")) stage = Pull;
  else if (!std::strcmp(name, "Kernel_OutputPushFine")) stage = Push;
  else return;
  s.kernels.insert_or_assign(stock, Record{stage, context});
  if (s.failed || stage != Push) return;
  s.context = context;
  s.check_device = true;
  s.ResetHistory();
  constexpr const char* entry[]{"HsfUiHistory", "HsfUiGuide", "HsfUiTrack", "HsfUiApply", "HsfUiSnapshot"};
  std::array<uint64_t, ShaderCount> loaded{};
  for (unsigned i = 0; i < loaded.size(); ++i) {
    uint64_t handle = 0;
    if (create(context, kNativeUiImage, static_cast<uint32_t>(sizeof(kNativeUiImage)), entry[i], flags,
               &handle, 256, 1, 1, 0) != 0 || !(loaded[i] = chain(handle))) {
      s.failed = true;
      if (log) log("Native UI: embedded kernels could not initialize. Native reconstruction retained.");
      return;
    }
  }
  s.shaders = loaded;
  if (log) log("Native UI: dynamic-resolution static and motion kernels initialized.");
}

inline bool Allocate(Pipeline& s, ID3D12GraphicsCommandList* cmd) {
  const uint64_t needed = s.RequiredBytes();
  if (!needed) return false;
  if (!s.check_device && s.workspace && s.workspace_bytes >= needed) return true;
  ComPtr<ID3D12Device> device;
  if (FAILED(cmd->GetDevice(IID_PPV_ARGS(&device)))) return false;
  if (s.workspace) {
    if (s.device.Get() != device.Get()) return false;
    if (s.workspace_bytes >= needed) {
      s.check_device = false;
      return true;
    }
    s.workspace.Reset();
    s.workspace_bytes = 0;
  }
  s.device = device;
  D3D12_HEAP_PROPERTIES heap{};
  heap.Type = D3D12_HEAP_TYPE_DEFAULT;
  D3D12_RESOURCE_DESC d{};
  d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
  d.Width = needed;
  d.Height = 1;
  d.DepthOrArraySize = d.MipLevels = 1;
  d.SampleDesc.Count = 1;
  d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
  d.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
  s.check_device = false;
  if (FAILED(s.device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &d,
      D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, IID_PPV_ARGS(&s.workspace)))) {
    return false;
  }
  s.workspace_bytes = needed;
  return true;
}

inline void Barrier(ID3D12GraphicsCommandList* list, ID3D12Resource* resource) {
  D3D12_RESOURCE_BARRIER barrier{};
  barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
  barrier.UAV.pResource = resource;
  list->ResourceBarrier(1, &barrier);
}

template<class Args>
bool Call(Pipeline& s, Shader shader, Launch launch, void* cmd, const void* from, uint32_t grid, const Args& arguments) {
  alignas(8) std::array<uint8_t, 0x38> descriptor;
  std::memcpy(descriptor.data(), from, descriptor.size());
  Put(descriptor.data(), 0, s.shaders[shader]);
  Put(descriptor.data(), 8, grid);
  Put(descriptor.data(), 12, 1u);
  Put(descriptor.data(), 16, 1u);
  Put(descriptor.data(), 40, &arguments);
  Put(descriptor.data(), 48, static_cast<uint32_t>(sizeof(Args)));
  const int result = launch(cmd, descriptor.data(), 1);
  if (result) s.failed = true;
  return result == 0;
}

inline const Texture* Find(const std::unordered_map<uint64_t, Texture>& map, uint64_t handle) {
  const auto it = map.find(handle);
  return it != map.end() ? &it->second : nullptr;
}

template<size_t slot>
void AfterLaunch(void* command, const void* descriptor, uint32_t count, int status, Launch launch, Note log) {
  if (!enabled[slot] || status || !command || !descriptor || count != 1) return;
  const std::lock_guard lock(guard);
  auto& s = states[slot];
  if (s.failed || !s.shaders[Apply]) return;
  const auto kernel = s.kernels.find(Get<uint64_t>(descriptor, 0));
  if (kernel == s.kernels.end() || kernel->second.context != s.context) return;
  const auto args = Get<const uint8_t*>(descriptor, 40);
  const auto bytes = Get<uint32_t>(descriptor, 48);
  if (!args) return;
  auto* cmd = static_cast<ID3D12GraphicsCommandList*>(command);
  const DWORD thread = GetCurrentThreadId();
  switch (kernel->second.stage) {
    case Prep: {
      if (s.thread && s.thread != thread) s.ResetHistory();
      s.thread = thread;
      s.current_list = command;
      s.phase = -1.0f;
      const Texture* src = (bytes == 184 && !Get<uint64_t>(args, 48)) ? Find(s.read, Get<uint64_t>(args, 0)) : nullptr;
      if (!src || !IsSupportedColor(*src)) {
        s.ResetHistory();
        break;
      }
      s.ConfigureSize(src->width, src->height);
      ++s.serial;
      s.valid[s.serial % Slots] = false;
      if (!Allocate(s, cmd)) { s.failed = true; break; }
      const HistoryArgs input{Get<uint64_t>(args, 0), s.Color(s.serial), s.width, s.height};
      if (Call(s, History, launch, command, descriptor, (s.Pixels() + 255) / 256, input))
        Barrier(cmd, s.workspace.Get());
      break;
    }
    case Fused: {
      if (s.thread != thread || !s.serial || !s.workspace || s.valid[s.serial % Slots] || bytes != 248 ||
          Get<uint32_t>(args, 120) != s.width || Get<uint32_t>(args, 124) != s.height ||
          Get<uint64_t>(args, 136) || Get<uint64_t>(args, 144) ||
          Get<uint32_t>(args, 232) != 8) break;
      const uint32_t guide_w = Get<uint32_t>(args, 224);
      if (guide_w < s.width || (guide_w % 8) != 0) break;
      const Texture* cue = Find(s.read, Get<uint64_t>(args, 16));
      if (!cue || cue->format != DXGI_FORMAT_R16G16_FLOAT || cue->width != s.qw || cue->height != s.qh) break;
      const uint64_t g0 = Get<uint64_t>(args, 176);
      const uint64_t g1 = Get<uint64_t>(args, 184);
      if (!g0 || !g1) break;
      const GuideArgs input{Get<uint64_t>(args, 16), g0, g1, s.Cue(s.serial),
                            s.width, s.height, s.qw, s.qh, guide_w};
      Barrier(cmd, nullptr);
      if (!Call(s, Guide, launch, command, descriptor, (s.CueBytes() + 255) / 256, input)) break;
      Barrier(cmd, s.workspace.Get());
      s.valid[s.serial % Slots] = true;
      if (s.serial >= 3 && s.valid[(s.serial - 1) % Slots] && s.valid[(s.serial - 2) % Slots]) {
        const auto source = s.Sources();
        if (Call(s, Track, launch, command, descriptor, s.Tiles(), source)) Barrier(cmd, s.workspace.Get());
      }
      break;
    }
    case Pull:
      s.current_list = command;
      s.phase = bytes == 152 ? Get<float>(args, 144) : -1.0f;
      break;
    case Push: {
      if (s.thread != thread || s.current_list != command || s.serial < 3 || !s.workspace || bytes != 72 ||
          !(s.phase > 0 && s.phase < 1) || !s.valid[s.serial % Slots] || !s.valid[(s.serial - 1) % Slots] ||
          !s.valid[(s.serial - 2) % Slots]) break;
      const auto surface = Get<uint64_t>(args, 8);
      const Texture* dst = Find(s.write, surface);
      if (!dst || dst->format != DXGI_FORMAT_R10G10B10A2_UNORM || dst->width != s.width || dst->height != s.height) break;
      const HistoryArgs snap{surface, s.Scratch(), s.width, s.height};
      const OutputArgs input{s.Sources(), surface, s.Scratch(), s.phase, 1};
      s.phase = -1.0f;
      Barrier(cmd, nullptr);
      if (Call(s, Snapshot, launch, command, descriptor, (s.Pixels() + 255) / 256, snap)) {
        Barrier(cmd, s.workspace.Get());
        if (Call(s, Apply, launch, command, descriptor, (s.Pixels() + 255) / 256, input)) {
          Barrier(cmd, nullptr);
          if (++s.applied == 1 && log) {
            char line[160]{};
            std::snprintf(line, sizeof(line),
                          "Native UI + CAS-Lite: dynamic correction applied at %ux%u.", s.width, s.height);
            log(line);
          }
        }
      }
      break;
    }
  }
  if (s.failed && log) log("Native UI: experimental path disabled after a native launch failure.");
}

inline void Stop() {
  const std::lock_guard lock(guard);
  for (auto& s : states) {
    s.shaders = {};
    s.kernels.clear();
    s.read.clear();
    s.write.clear();
    s.workspace.Reset();
    s.workspace_bytes = 0;
    s.width = s.height = s.qw = s.qh = s.tiles_x = s.tiles_y = 0;
    s.ResetHistory();
    s.failed = false;
    s.applied = 0;
    s.context = nullptr;
  }
  for (auto& active : enabled) active = false;
}
}  // namespace hsf::native_ui
