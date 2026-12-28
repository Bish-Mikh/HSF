#include "candidate_bicubic.h"
#include "fractional_fg.h"
#include "hook_patch.h"
#include "standalone_reflex2.h"

#include <windows.h>
#include <sl.h>
#include <sl_core_api.h>

#include <cstdio>
#include <cstring>
#include <cwchar>
#include <iterator>

namespace {
HANDLE logfile = INVALID_HANDLE_VALUE;
HANDLE instance_event = nullptr;
PFun_slInit* original_init = nullptr;
hsf::hookpatch::HookSet init_trace;

bool AcquireProcessInstance() {
  wchar_t name[96]{};
  std::swprintf(name, std::size(name), L"Local\\HSF_Standalone_NativeFractional_%lu", GetCurrentProcessId());
  SetLastError(ERROR_SUCCESS);
  const HANDLE handle = CreateEventW(nullptr, TRUE, FALSE, name);
  if (!handle) return true;
  if (GetLastError() == ERROR_ALREADY_EXISTS) {
    CloseHandle(handle);
    return false;
  }
  instance_event = handle;
  return true;
}

void Log(const char* line) {
  if (logfile == INVALID_HANDLE_VALUE) return;
  DWORD written{};
  WriteFile(logfile, line, static_cast<DWORD>(std::strlen(line)), &written, nullptr);
  WriteFile(logfile, "\r\n", 2, &written, nullptr);
}

sl::Result TraceInit(const sl::Preferences& preferences, uint64_t sdk_version) {
  const auto result = original_init(preferences, sdk_version);
  char line[200];
  std::snprintf(line, sizeof(line), "Game slInit result %d, SDK 0x%llx, requested features %u, plugin paths %u",
                static_cast<int>(result), sdk_version, preferences.numFeaturesToLoad, preferences.numPathsToPlugins);
  Log(line);
  return result;
}

bool MatchesSelectedExecutable() {
  wchar_t target[32768]{};
  const DWORD capacity = static_cast<DWORD>(std::size(target));
  SetLastError(ERROR_SUCCESS);
  const DWORD length = GetEnvironmentVariableW(L"NATIVE_FRACTIONAL_TARGET_EXE", target, capacity);
  if (!length) return GetLastError() == ERROR_ENVVAR_NOT_FOUND;
  if (length >= capacity) return false;

  wchar_t image[std::size(target)]{};
  const DWORD image_length = GetModuleFileNameW(nullptr, image, capacity);
  return image_length == length && CompareStringOrdinal(target, length, image, image_length, TRUE) == CSTR_EQUAL;
}

void OpenLog(HMODULE self) {
  wchar_t path[32768]{};
  const DWORD capacity = static_cast<DWORD>(std::size(path));
  const DWORD override_length = GetEnvironmentVariableW(L"NATIVE_FRACTIONAL_LOG", path, capacity);
  if (override_length >= capacity) return;
  if (!override_length) {
    const DWORD length = GetModuleFileNameW(self, path, capacity);
    if (!length || length >= capacity) return;
    auto* filename = std::wcsrchr(path, L'\\');
    constexpr wchar_t log_name[] = L"NativeFractionalDLSSG.log";
    if (!filename || filename + 1 - path + std::size(log_name) > capacity) return;
    std::wmemcpy(filename + 1, log_name, std::size(log_name));
  }
  logfile = CreateFileW(path, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                       OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
}

DWORD WINAPI InstallWhenGameLoadsStreamline(void* module) {
  if (!MatchesSelectedExecutable()) return 0;
  if (!AcquireProcessInstance()) return 0;
  OpenLog(static_cast<HMODULE>(module));
  Log("Native fractional DLSS-G bootstrap started (PacingHold + Reflex 2 Frame Warp)");
  hsf::candidate::Configure(true, Log);
  hsf::standalone_r2::Start(static_cast<HMODULE>(module), Log);
  Log("Fractional Dynamic follows NVIDIA Dynamic MFG.");
#ifdef NATIVE_PROVIDER_PROBE
  Log("Provider observation only. Scheduling and phases pass through untouched.");
  for (unsigned retry = 0; retry < 900; ++retry) {
    hsf::fractional::ProbeProviders(Log);
    Sleep(200);
  }
  return 0;
#endif
  bool trace_pending = GetEnvironmentVariableW(L"NATIVE_FRACTIONAL_TRACE_INIT", nullptr, 0) != 0;
  const ULONGLONG deadline = GetTickCount64() + 360000;
  while (GetTickCount64() < deadline) {
    if (trace_pending) {
      if (const auto mod = GetModuleHandleW(L"sl.interposer.dll")) {
        if (const auto init = GetProcAddress(mod, "slInit"))
          init_trace.Add("Streamline initialization trace", reinterpret_cast<void*>(init),
                         reinterpret_cast<void*>(TraceInit), reinterpret_cast<void**>(&original_init), Log);
        trace_pending = false;
      }
    }
    hsf::standalone_r2::Poll();
    // The candidate hook must precede the provider's kernel creation, so poll
    // quickly while it is requested and not yet resolved.
    const bool candidate_done = hsf::candidate::InstallNative(Log);
    if (hsf::fractional::InstallNative(Log) && candidate_done) return 0;
    Sleep(trace_pending || !candidate_done ? 5 : 100);
  }
  Log("Timed out waiting for the game's native Streamline and DLSS-G provider");
  return 0;
}
}

BOOL WINAPI DllMain(HINSTANCE module, DWORD reason, LPVOID) {
  if (reason != DLL_PROCESS_ATTACH) return TRUE;
  DisableThreadLibraryCalls(module);
  // The worker and installed callbacks must remain callable even if the game
  // releases a dynamically loaded XInput module.
  HMODULE pinned = nullptr;
  if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
                          reinterpret_cast<LPCWSTR>(module), &pinned)) return TRUE;
  const HANDLE thread = CreateThread(nullptr, 0, InstallWhenGameLoadsStreamline, module, 0, nullptr);
  if (thread) CloseHandle(thread);
  return TRUE;
}
