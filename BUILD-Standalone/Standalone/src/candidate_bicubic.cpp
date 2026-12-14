#include "candidate_bicubic.h"
#include "candidate_bicubic_clean_image.h"
#include "hook_patch.h"
#include "../../native-ui/native_ui.h"

#include <windows.h>
#include <psapi.h>
#include <bcrypt.h>
#include <d3d12.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <iterator>
#include <mutex>
#include <unordered_map>

namespace hsf::candidate {
namespace {

using Create = int (*)(void*, const void*, uint32_t, const char*, uint32_t, uint64_t*,
                       uint32_t, uint32_t, int, uint64_t);
using Launch = int (*)(void*, const void*, uint32_t);

constexpr wchar_t kProviderNames[][20] = {L"160_E658700.bin", L"nvngx_dlssg.dll"};
constexpr char kProviderHash[] = "cadee1aa6db3907babdc3285da2aebc4553d92b89c38ba3eae8abd8bba1bea72";
constexpr uintptr_t kCreateOffset = 0x30890;
constexpr uintptr_t kLaunchOffset = 0x2b40;
constexpr uint32_t kCandidateArgumentLength = 248;
constexpr char kVendorKernelName[] = "Kernel_BlendCandidatesFused";
constexpr char kPostKernelName[] = "HsfSplitPathBicubicPost";
constexpr uint8_t kCreateEntry[] = {0x40, 0x55, 0x53, 0x56, 0x57, 0x41, 0x54,
                                    0x41, 0x55, 0x41, 0x56, 0x41, 0x57};
constexpr uint8_t kLaunchEntry[] = {0x48, 0x89, 0x6c, 0x24, 0x10, 0x48, 0x89,
                                    0x74, 0x24, 0x18, 0x57};

template<class T>
T ReadArg(const uint8_t* bytes, unsigned offset) {
  T v{};
  std::memcpy(&v, bytes + offset, sizeof(T));
  return v;
}

template<class T>
void WriteDesc(uint8_t* bytes, unsigned offset, const T& v) {
  std::memcpy(bytes + offset, &v, sizeof(T));
}

constexpr size_t kSlots = 2;
std::mutex lock;
std::mutex install_lock;
hookpatch::HookSet hooks;
hookpatch::HookSet ui_view_hooks;
Create create_original[kSlots]{};
Launch launch_original[kSlots]{};
HMODULE provider_modules[kSlots]{};
HMODULE rejected_modules[8]{};
size_t rejected_count = 0;
void (*native_log)(const char*) = nullptr;

struct Mapping {
  uint64_t post_kernel = 0;
  void* context = nullptr;
};
std::array<std::unordered_map<uint64_t, Mapping>, kSlots> post_kernels;
std::atomic<bool> requested{false}, installed{false}, refused{false};
std::atomic<uint64_t> stock_created{0}, replacement_created{0}, replacement_dispatches{0}, failures{0};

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

uint64_t Chained(uint64_t object) {
  if (!object) return 0;
  MEMORY_BASIC_INFORMATION info{};
  const auto field = reinterpret_cast<const void*>(object + 0x38);
  if (!VirtualQuery(field, &info, sizeof(info)) || info.State != MEM_COMMIT ||
      info.Protect == PAGE_NOACCESS || (info.Protect & PAGE_GUARD)) return 0;
  return *reinterpret_cast<const uint64_t*>(field);
}

template<size_t slot>
int OnCreate(void* context, const void* image, uint32_t length, const char* name, uint32_t id,
             uint64_t* handle, uint32_t x, uint32_t y, int z, uint64_t shared) {
  const int stock = create_original[slot](context, image, length, name, id, handle, x, y, z, shared);
  const auto stock_chained = stock == 0 && handle && *handle ? Chained(*handle) : 0;
  if (stock_chained) {
    const std::lock_guard guard(lock);
    post_kernels[slot].erase(stock_chained);
  }
  native_ui::OnCreate<slot>(context, name, stock_chained, id, create_original[slot], Chained, native_log);
  if (!requested.load()) return stock;
  if (!name || std::strcmp(name, kVendorKernelName) != 0) return stock;
  ++stock_created;
  if (stock != 0 || !handle || !*handle || !stock_chained || x != 256 || y != 1 || z != 1) {
    ++failures;
    return stock;
  }
  // Create our 100% clean-room Split-Path Contrast-Adaptive Anti-Ringing Bicubic post-pass kernel.
  // Stock Kernel_BlendCandidatesFused runs untouched first so neural guides stay bit-identical to stock.
  uint64_t post_handle = 0;
  const int status = create_original[slot](context, kCleanBicubicPostImage,
                                           static_cast<uint32_t>(sizeof(kCleanBicubicPostImage)),
                                           kPostKernelName, id, &post_handle, x, y, z, 0);
  const auto post_chained = status == 0 ? Chained(post_handle) : 0;
  if (status != 0 || !post_chained) {
    ++failures;
    if (native_log) native_log("Clean-Room Bicubic post-pass: kernel creation failed; stock resampling retained.");
    return stock;
  }
  {
    const std::lock_guard guard(lock);
    auto& maps = post_kernels[slot];
    for (auto it = maps.begin(); it != maps.end();)
      it = it->second.context != context ? maps.erase(it) : std::next(it);
    maps.erase(post_chained);
    maps.insert_or_assign(stock_chained, Mapping{post_chained, context});
  }
  ++replacement_created;
  if (native_log) native_log("Clean-Room Bicubic post-pass: dynamic-resolution 248B Contrast-AR kernel initialized.");
  return stock;
}

template<size_t slot>
int OnLaunch(void* commands, const void* descriptors, uint32_t count) {
  // Always execute stock vendor kernel untouched first (preserves exact stock neural guides).
  const int status = launch_original[slot](commands, descriptors, count);

  if (status == 0 && requested.load() && commands && descriptors && count == 1) {
    const auto* descriptor = static_cast<const uint8_t*>(descriptors);
    const auto original = *reinterpret_cast<const uint64_t*>(descriptor);
    const auto* args = *reinterpret_cast<const uint8_t* const*>(descriptor + 0x28);
    const auto size = *reinterpret_cast<const uint32_t*>(descriptor + 0x30);
    uint64_t post = 0;
    {
      const std::lock_guard guard(lock);
      const auto found = post_kernels[slot].find(original);
      if (found != post_kernels[slot].end()) post = found->second.post_kernel;
    }
    if (post && args && size == kCandidateArgumentLength) {
      const uint32_t mvecW = ReadArg<uint32_t>(args, 112);
      const uint32_t mvecH = ReadArg<uint32_t>(args, 116);
      const uint32_t outW  = ReadArg<uint32_t>(args, 120);
      const uint32_t outH  = ReadArg<uint32_t>(args, 124);
      if (outW >= 640 && outW <= 7680 && outH >= 360 && outH <= 4320 &&
          mvecW >= 160 && mvecW <= outW && mvecH >= 90 && mvecH <= outH) {
        static std::atomic<bool> logged_once{false};
        if (!logged_once.exchange(true) && native_log) {
          char line[320];
          std::snprintf(line, sizeof(line),
                        "Clean-Room Bicubic first dispatch: out=%ux%u mvec=%ux%u hasHud=%u grid=%ux%ux%u "
                        "texA=%llx texB=%llx aux=%llx wB=%llx wA=%llx wgt=%llx s0=%llx s1=%llx",
                        outW, outH, mvecW, mvecH, static_cast<unsigned>(ReadArg<uint8_t>(args, 128)),
                        ReadArg<uint32_t>(descriptor, 8), ReadArg<uint32_t>(descriptor, 12),
                        ReadArg<uint32_t>(descriptor, 16),
                        static_cast<unsigned long long>(ReadArg<uint64_t>(args, 0)),
                        static_cast<unsigned long long>(ReadArg<uint64_t>(args, 8)),
                        static_cast<unsigned long long>(ReadArg<uint64_t>(args, 16)),
                        static_cast<unsigned long long>(ReadArg<uint64_t>(args, 24)),
                        static_cast<unsigned long long>(ReadArg<uint64_t>(args, 32)),
                        static_cast<unsigned long long>(ReadArg<uint64_t>(args, 40)),
                        static_cast<unsigned long long>(ReadArg<uint64_t>(args, 152)),
                        static_cast<unsigned long long>(ReadArg<uint64_t>(args, 160)));
          native_log(line);
        }

        // Pass the EXACT 248-byte vendor descriptor & argument block untouched, swapping only the kernel handle.
        alignas(8) std::array<uint8_t, 0x38> post_desc{};
        std::memcpy(post_desc.data(), descriptor, post_desc.size());
        WriteDesc(post_desc.data(), 0, post);

        auto* cmd = static_cast<ID3D12GraphicsCommandList*>(commands);
        native_ui::Barrier(cmd, nullptr);
        const int post_status = launch_original[slot](commands, post_desc.data(), 1);
        if (post_status == 0) {
          native_ui::Barrier(cmd, nullptr);
          ++replacement_dispatches;
        } else {
          ++failures;
          const std::lock_guard guard(lock);
          auto& maps = post_kernels[slot];
          const auto found = maps.find(original);
          if (found != maps.end() && found->second.post_kernel == post) maps.erase(found);
          if (native_log) native_log("Clean-Room Bicubic post-pass: launch failed; mapping retired, stock path retained.");
        }
      }
    }
  }

  native_ui::AfterLaunch<slot>(commands, descriptors, count, status, launch_original[slot], native_log);

  static std::atomic<ULONGLONG> next_report{0};
  const auto now = GetTickCount64();
  ULONGLONG due = next_report.load();
  if (now >= due && next_report.compare_exchange_strong(due, now + 5000) && native_log) {
    char line[260];
    std::snprintf(line, sizeof(line),
                  "Clean-Room Bicubic: stock kernels %llu, post kernels %llu, dispatches %llu, failures %llu",
                  stock_created.load(), replacement_created.load(), replacement_dispatches.load(), failures.load());
    native_log(line);
  }
  return status;
}

bool Rejected(HMODULE module) {
  for (size_t i = 0; i < rejected_count; ++i)
    if (rejected_modules[i] == module) return true;
  return false;
}

void RejectModule(HMODULE module, const char* message) {
  if (rejected_count < std::size(rejected_modules)) rejected_modules[rejected_count++] = module;
  if (native_log) native_log(message);
}

template<size_t slot>
bool InstallSlot(HMODULE module) {
  auto* base = reinterpret_cast<uint8_t*>(module);
  auto* create = base + kCreateOffset;
  auto* launch = base + kLaunchOffset;
  if (std::memcmp(create, kCreateEntry, sizeof(kCreateEntry)) ||
      std::memcmp(launch, kLaunchEntry, sizeof(kLaunchEntry))) return false;
  provider_modules[slot] = module;
  if (!hooks.Add(slot == 0 ? "Bicubic post launch (cached)" : "Bicubic post launch (bundled)", launch,
                 reinterpret_cast<void*>(&OnLaunch<slot>), reinterpret_cast<void**>(&launch_original[slot]), native_log) ||
      !hooks.Add(slot == 0 ? "Bicubic post create (cached)" : "Bicubic post create (bundled)", create,
                 reinterpret_cast<void*>(&OnCreate<slot>), reinterpret_cast<void**>(&create_original[slot]), native_log)) {
    return false;
  }
  native_ui::Attach<slot>(module, ui_view_hooks, native_log);
  return true;
}

void TryInstall() {
  if (!requested || refused) return;
  for (size_t slot = 0; slot < kSlots; ++slot) {
    if (provider_modules[slot]) continue;
    const HMODULE seen = GetModuleHandleW(kProviderNames[slot]);
    if (!seen || Rejected(seen)) continue;
    HMODULE module = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS, reinterpret_cast<LPCWSTR>(seen), &module)) continue;
    if (!MatchesHash(module, kProviderHash)) {
      FreeLibrary(module);
      RejectModule(seen, "Clean-Room Bicubic: a loaded DLSS-G provider is not the verified build; stock resampling retained.");
      continue;
    }
    const bool ok = slot == 0 ? InstallSlot<0>(module) : InstallSlot<1>(module);
    if (!ok) {
      ui_view_hooks.RemoveAll(native_log);
      native_ui::Stop();
      hooks.RemoveAll(native_log);
      if (provider_modules[slot] != module) FreeLibrary(module);
      for (auto& held : provider_modules) {
        if (held) FreeLibrary(held);
        held = nullptr;
      }
      { const std::lock_guard guard(lock); for (auto& maps : post_kernels) maps.clear(); }
      refused = true;
      installed = false;
      if (native_log) native_log("Clean-Room Bicubic: provider entry points or hooks unavailable; stock resampling retained.");
      return;
    }
    installed = true;
    if (native_log)
      native_log(slot == 0 ? "Clean-Room Bicubic: dynamic-resolution hooks installed on driver-cached provider."
                           : "Clean-Room Bicubic: dynamic-resolution hooks installed on bundled provider.");
  }
}
}  // namespace

void Configure(bool enabled, void (*log)(const char*)) {
  const std::lock_guard guard(install_lock);
  requested = enabled;
  native_log = log;
  if (!enabled && log) log("Candidate resampling: stock bilinear (diagnostic override).");
  else if (enabled && log) log("Candidate resampling: Clean-Room Split-Path Contrast-AR Bicubic (any resolution).");
}

bool InstallNative(void (*log)(const char*)) {
  if (!requested) return true;
  const std::lock_guard guard(install_lock);
  if (!requested) return true;
  (void)log;
  TryInstall();
  return refused || installed.load();
}

void Stop(bool exiting, void (*log)(const char*)) {
  requested = false;
  if (exiting) return;
  const std::lock_guard install_guard(install_lock);
  ui_view_hooks.RemoveAll(log);
  native_ui::Stop();
  hooks.RemoveAll(log);
  for (auto& held : provider_modules) {
    if (held) FreeLibrary(held);
    held = nullptr;
  }
  { const std::lock_guard guard(lock); for (auto& maps : post_kernels) maps.clear(); }
  installed = false;
  refused = true;
}

Stats Read() {
  return {requested.load(), installed.load(), installed.load() && replacement_created.load() != 0,
          stock_created.load(), replacement_created.load(), replacement_dispatches.load(), failures.load()};
}

}  // namespace hsf::candidate
